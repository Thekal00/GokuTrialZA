#include "lib.hpp"
#include <cstdint>
#include <cstdio>
#include <cstring>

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

namespace nn::fs {
    struct FileHandle {
        void* handle;
    };

    enum OpenMode {
        OpenMode_Read   = 1 << 0,
        OpenMode_Write  = 1 << 1,
        OpenMode_Append = 1 << 2,
    };

    Result MountSdCardForDebug(const char* name);
    Result CreateFile(const char* path, int64_t size);
    Result OpenFile(FileHandle* outFile, const char* path, int mode);
    Result WriteFile(FileHandle file, int64_t offset, const void* buffer, size_t size, const int& option);
    void CloseFile(FileHandle file);
}

namespace {
    // Verified v2.0.2 (BID=BCE5D5393B5AA3A8) player base pointer
    constexpr uintptr_t OFFSET_PLAYER_BASE_PTR = 0x047D27A0;

    alignas(0x1000) uint8_t g_ThreadStack[0x4000];
    nn::os::ThreadType g_FlightThread;

    bool g_FlightEnabled = false;
    bool g_PrevR3Pressed = false;
    bool g_SdMounted     = false;

    void WriteDebugLog(const char* msg) {
        if (!g_SdMounted) {
            if (R_SUCCEEDED(nn::fs::MountSdCardForDebug("sd"))) {
                g_SdMounted = true;
            } else {
                return;
            }
        }
        nn::fs::CreateFile("sd:/goku_debug.txt", 0);
        nn::fs::FileHandle fh{};
        if (R_SUCCEEDED(nn::fs::OpenFile(&fh, "sd:/goku_debug.txt", nn::fs::OpenMode_Write | nn::fs::OpenMode_Append))) {
            int zero = 0;
            nn::fs::WriteFile(fh, 0, msg, std::strlen(msg), zero);
            nn::fs::CloseFile(fh);
        }
    }

    uintptr_t ResolveMainBase() {
        // Primary: exlaunch's own relocated Main module info
        const uintptr_t exlMain = exl::util::GetModuleInfo(exl::util::ModuleIndex::Main).m_Total.m_Start;
        if (exlMain != 0) return exlMain;

        // Fallback: standard ZA Recomp main module base (subsdk9 is at 0x7006200000, main is at 0x7000400000 or 0x7000200000)
        return 0x7000400000ULL;
    }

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

        const uintptr_t mainBase = ResolveMainBase();
        char buf[160];
        std::snprintf(buf, sizeof(buf), "Thread started! mainBase=0x%llx\r\n", static_cast<unsigned long long>(mainBase));
        WriteDebugLog(buf);

        while (true) {
            nn::os::SleepThread(2'000'000); // 2ms (~500 Hz) to outpace game gravity loop

            const uint64_t buttons = PollAllControllers();

            // Toggle Flight Mode on R3 (V key)
            const bool r3Down = (buttons & BTN_STICKR) != 0;
            if (r3Down && !g_PrevR3Pressed) {
                g_FlightEnabled = !g_FlightEnabled;
                std::snprintf(buf, sizeof(buf), "Toggle R3 pressed! FlightEnabled=%d buttons=0x%llx\r\n",
                              g_FlightEnabled ? 1 : 0, static_cast<unsigned long long>(buttons));
                WriteDebugLog(buf);
            }
            g_PrevR3Pressed = r3Down;

            if (!g_FlightEnabled || !mainBase) {
                continue;
            }

            // Resolve player physics struct: [[[[main + 0x047D27A0] + 0x248] + 0x0] + 0x3B0]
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
