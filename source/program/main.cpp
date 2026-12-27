#include "lib.hpp"
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cmath>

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
    uint32_t g_AirTicks = 0;
    bool g_LoggedP1 = false;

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

    struct PlayerStructs {
        uintptr_t p0;
        uintptr_t p1;
        uintptr_t p2;
        uintptr_t p3;
    };

    PlayerStructs ResolvePlayerStructs(uintptr_t mainBase) {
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

            float radius = *reinterpret_cast<float*>(p3 + 0xB0);
            float height = *reinterpret_cast<float*>(p3 + 0xB4);
            if (radius > 0.25f && radius < 0.35f && height > 1.50f && height < 1.60f) {
                g_CachedGlobalOffset = off;
                return { p0, p1, p2, p3 };
            }
        }

        g_CachedGlobalOffset = 0;
        return { 0, 0, 0, 0 };
    }

    void DumpP1AndP2High(uintptr_t p1, uintptr_t p2) {
        char buf[160];
        if (IsValidHeapPtr(p1)) {
            for (uintptr_t off = 0x0; off <= 0x600; off += 0x4) {
                float val = *reinterpret_cast<float*>(p1 + off);
                if (val > 1.50f && val < 2.95f && val != 2.000f) {
                    std::snprintf(buf, sizeof(buf), "[GokuFlight] P1_SCAN p1+0x%llx = %.4f",
                                  static_cast<unsigned long long>(off), static_cast<double>(val));
                    LogToZALog(buf);
                }
            }
        }
        if (IsValidHeapPtr(p2)) {
            for (uintptr_t off = 0x800; off <= 0xC00; off += 0x4) {
                float val = *reinterpret_cast<float*>(p2 + off);
                if (val > 1.50f && val < 2.95f && val != 2.000f) {
                    std::snprintf(buf, sizeof(buf), "[GokuFlight] P2HI_SCAN p2+0x%llx = %.4f",
                                  static_cast<unsigned long long>(off), static_cast<double>(val));
                    LogToZALog(buf);
                }
            }
        }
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
        LogToZALog("[GokuFlight] Smooth Climb Restored + p2+0x7e4 Lock + P1 Scan");

        while (true) {
            svcSleepThread(1'000'000);

            const PadInput pad = PollAllControllers();

            // Toggle Flight Mode on R3 (V key)
            const bool r3Down = (pad.buttons & BTN_STICKR) != 0;
            if (r3Down && !g_PrevR3Pressed) {
                g_FlightEnabled = !g_FlightEnabled;
                g_AirTicks = 0;
                g_LoggedP1 = false;
                if (g_FlightEnabled) {
                    g_CachedGlobalOffset = 0;
                    LogToZALog("[GokuFlight] Flight ON");
                } else {
                    LogToZALog("[GokuFlight] Flight OFF");
                }
            }
            g_PrevR3Pressed = r3Down;

            if (!g_FlightEnabled) {
                continue;
            }

            PlayerStructs ps = ResolvePlayerStructs(mainBase);
            if (!IsValidHeapPtr(ps.p2) || !IsValidHeapPtr(ps.p3)) {
                continue;
            }

            // Leave p3 + 0x94 completely untouched so he climbs smoothly with zero ground-snap!
            // Reset p2 + 0x7e4 (saw 0.1504 -> 1.2375 midair)
            *reinterpret_cast<float*>(ps.p2 + 0x7e4) = 0.0f;

            // At ~2.2 seconds of continuous climb (135 ticks), log any 1.50..2.95s timer in p1 or p2+0x800..0xC00
            if (pad.buttons & BTN_B) {
                g_AirTicks++;
            }
            if (g_AirTicks >= 135 && !g_LoggedP1) {
                g_LoggedP1 = true;
                DumpP1AndP2High(ps.p1, ps.p2);
            }

            const float speedMult = (pad.buttons & BTN_L) ? 2.5f : 1.0f;

            // Smooth camera-aligned lateral boost when steering with WASD
            float* vx = reinterpret_cast<float*>(ps.p3 + 0xC0);
            float* vz = reinterpret_cast<float*>(ps.p3 + 0xC8);
            const float stickMag = std::sqrt(pad.stickLX * pad.stickLX + pad.stickLY * pad.stickLY);
            if (stickMag > 0.1f) {
                const float horizSpeed = std::sqrt((*vx) * (*vx) + (*vz) * (*vz));
                if (horizSpeed > 0.05f && horizSpeed < (12.0f * speedMult)) {
                    const float targetSpeed = 12.0f * speedMult;
                    *vx = (*vx / horizSpeed) * targetSpeed;
                    *vz = (*vz / horizSpeed) * targetSpeed;
                }
            }

            // Vertical velocity (+0xC4): F = ascend, ` = descend, release = hover
            float* yVelocity = reinterpret_cast<float*>(ps.p3 + 0xC4);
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
