#include <windows.h>

#include <atomic>
#include <cstring>
#include <memory>
#include <optional>

#include <bddisasm.h>

#include <spdlog/spdlog.h>
#include <utility/Module.hpp>
#include <utility/PointerHook.hpp>
#include <utility/Scan.hpp>

#include "MopicViewportSize.hpp"

namespace uevr::viewport_size {
namespace {

using GetSizeXY = int32_t* (*)(const void*, int32_t*);

constexpr uint32_t FIRST_SLOT = 1; // behind the destructor
constexpr uint32_t LAST_SLOT = 8;
constexpr int MAX_ATTEMPTS = 50;

std::atomic<GetSizeXY> g_original{};
std::atomic<const void*> g_viewport{};
std::atomic<uint64_t> g_wanted{}; // width << 32 | height
std::atomic<uint32_t> g_game_thread{};
std::unique_ptr<PointerHook> g_hook{};

bool readable(const void* address, size_t size) {
    return address != nullptr && !IsBadReadPtr(address, size);
}

// Whether `function` does nothing but copy {width, height} out of `object`: straight code that loads both from [rcx+n]
// and returns. Decoded, not called.
bool copies_size(const uint8_t* function, const uint8_t* object, int32_t width, int32_t height) {
    const auto* ip = function;
    std::optional<uint64_t> width_at{};
    bool both = false;

    for (int i = 0; i < 16; ++i) {
        if (!readable(ip, 16)) {
            return false;
        }
        const auto ix = utility::decode_one(const_cast<uint8_t*>(ip), 16);
        if (!ix) {
            return false;
        }
        if (i == 0 && ix->Instruction == ND_INS_JMPNR && ix->Operands[0].Type == ND_OP_OFFS) { // a thunk
            ip += ix->Length + static_cast<int64_t>(ix->Operands[0].Info.RelativeOffset.Rel);
            continue;
        }
        if (ix->Category == ND_CAT_RET) {
            return both;
        }
        if (ix->Category == ND_CAT_CALL || ix->Category == ND_CAT_COND_BR || ix->Category == ND_CAT_UNCOND_BR) {
            return false;
        }

        if (ix->OperandsCount >= 2 && ix->Operands[1].Type == ND_OP_MEM) {
            const auto& memory = ix->Operands[1].Info.Memory;
            if (memory.HasBase && memory.Base == NDR_RCX && !memory.HasIndex && memory.HasDisp && memory.Disp < 0x400) {
                int32_t value[2]{};
                if (!readable(object + memory.Disp, sizeof(value))) {
                    return false;
                }
                std::memcpy(value, object + memory.Disp, sizeof(value));
                if (ix->Operands[1].Size == sizeof(value)) {
                    both = both || (value[0] == width && value[1] == height);
                } else if (value[0] == width && !width_at) {
                    width_at = memory.Disp;
                } else if (width_at && memory.Disp == *width_at + sizeof(int32_t) && value[0] == height) {
                    both = true;
                }
            }
        }
        ip += ix->Length;
    }

    return false;
}

int32_t* get_size_xy(const void* self, int32_t* out) {
    auto* const result = g_original.load(std::memory_order_acquire)(self, out);
    const auto wanted = g_wanted.load(std::memory_order_relaxed);
    if (result == nullptr || wanted == 0 || self != g_viewport.load(std::memory_order_relaxed)) {
        return result;
    }

    if (GetCurrentThreadId() != g_game_thread.load(std::memory_order_relaxed)) {
        result[0] = static_cast<int32_t>(wanted >> 32);
        result[1] = static_cast<int32_t>(wanted & 0xFFFFFFFF);
    }
    return result;
}

} // namespace

void on_view(void* viewport, uint32_t engine_width, uint32_t engine_height) {
    g_viewport.store(viewport, std::memory_order_relaxed);
    if (g_hook != nullptr || viewport == nullptr || engine_width == 0 || engine_height == 0) {
        return;
    }

    static int attempts = 0;
    if (attempts >= MAX_ATTEMPTS) {
        return;
    }
    ++attempts;

    if (!readable(viewport, 0x400)) {
        return;
    }
    auto** const vtable = *reinterpret_cast<void***>(viewport);
    if (!readable(vtable, (LAST_SLOT + 1) * sizeof(void*))) {
        return;
    }

    const auto width = static_cast<int32_t>(engine_width);
    const auto height = static_cast<int32_t>(engine_height);
    const auto base = reinterpret_cast<uintptr_t>(utility::get_executable());
    for (uint32_t slot = FIRST_SLOT; slot <= LAST_SLOT; ++slot) {
        if (!copies_size(static_cast<const uint8_t*>(vtable[slot]), static_cast<const uint8_t*>(viewport), width, height)) {
            continue;
        }

        int32_t answer[2]{};
        const auto function = reinterpret_cast<GetSizeXY>(vtable[slot]);
        if (function(viewport, answer) != answer || answer[0] != width || answer[1] != height) {
            SPDLOG_WARN("[ViewportSize] Slot {} looks like GetSizeXY but does not answer {}x{}", slot, width, height);
            continue;
        }

        g_game_thread.store(GetCurrentThreadId(), std::memory_order_relaxed);
        g_original.store(function, std::memory_order_release);
        g_hook = std::make_unique<PointerHook>(&vtable[slot], reinterpret_cast<void*>(&get_size_xy));
        SPDLOG_INFO("[ViewportSize] FViewport::GetSizeXY is slot {} (exe+0x{:x}), {}x{}", slot, reinterpret_cast<uintptr_t>(function) - base, width, height);
        return;
    }

    if (attempts == MAX_ATTEMPTS) {
        SPDLOG_WARN("[ViewportSize] FViewport::GetSizeXY not found for {}x{}; the picture may be off centre", width, height);
    }
}

void on_engine_tick(uint32_t width, uint32_t height) {
    g_wanted.store(static_cast<uint64_t>(width) << 32 | height, std::memory_order_relaxed);
}

} // namespace uevr::viewport_size
