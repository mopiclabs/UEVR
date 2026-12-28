#include <windows.h>

#include <atomic>
#include <chrono>
#include <thread>

#include <spdlog/spdlog.h>
#include <utility/Logging.hpp>
#include <utility/Module.hpp>

#include "MopicSystemResolution.hpp"

namespace uevr::system_resolution {
namespace {

constexpr int MAX_SCANS = 6;
constexpr size_t MAX_CANDIDATES = 1024;

std::atomic<uint64_t> g_viewport_size{}; // width << 32 | height
std::atomic<uint64_t> g_view_size{};     // the same, of the engine's own view rectangles
std::atomic<uintptr_t> g_value{};
std::atomic<bool> g_scanning{};

// The committed, readable parts of the executable's sections with these characteristics.
std::vector<std::span<const uint8_t>> readable_sections(uint32_t wanted, uint32_t unwanted) {
    std::vector<std::span<const uint8_t>> out{};
    const auto base = reinterpret_cast<uintptr_t>(utility::get_executable());
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    const auto* section = IMAGE_FIRST_SECTION(nt);

    for (uint32_t i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section) {
        if ((section->Characteristics & wanted) != wanted || (section->Characteristics & unwanted) != 0) {
            continue;
        }

        auto at = base + section->VirtualAddress;
        const auto end = at + section->Misc.VirtualSize;
        while (at < end) {
            MEMORY_BASIC_INFORMATION info{};
            if (VirtualQuery(reinterpret_cast<const void*>(at), &info, sizeof(info)) == 0) {
                break;
            }
            const auto region_end = std::min<uintptr_t>(end, reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize);
            if (info.State == MEM_COMMIT && (info.Protect & (PAGE_NOACCESS | PAGE_GUARD | PAGE_EXECUTE)) == 0) {
                // Joined with the part before it, so an instruction across a page boundary is still seen.
                if (!out.empty() && reinterpret_cast<uintptr_t>(out.back().data() + out.back().size()) == at) {
                    out.back() = {out.back().data(), out.back().size() + (region_end - at)};
                } else {
                    out.push_back({reinterpret_cast<const uint8_t*>(at), region_end - at});
                }
            }
            at = region_end;
        }
    }

    return out;
}

void scan(uint64_t view_size, uint64_t viewport_size, int attempt) {
    const auto start = std::chrono::steady_clock::now();
    const auto base = reinterpret_cast<uintptr_t>(utility::get_executable());

    std::vector<References> candidates{};
    size_t data_bytes = 0;
    for (const auto data : readable_sections(IMAGE_SCN_MEM_WRITE, IMAGE_SCN_MEM_EXECUTE)) {
        data_bytes += data.size();
        for (const auto size : {view_size, viewport_size == view_size ? uint64_t{} : viewport_size}) {
            find_values(data, reinterpret_cast<uintptr_t>(data.data()), static_cast<int32_t>(size >> 32), static_cast<int32_t>(size & 0xFFFFFFFF), candidates);
        }
    }

    const auto found = candidates.size();
    if (found > MAX_CANDIDATES) {
        candidates.resize(MAX_CANDIDATES);
    }
    std::ranges::sort(candidates, {}, &References::address);
    for (const auto code : readable_sections(IMAGE_SCN_MEM_EXECUTE, 0)) {
        count_references(code, reinterpret_cast<uintptr_t>(code.data()), candidates);
    }

    const auto picked = pick(candidates);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    SPDLOG_INFO("[SystemResolution] Scan {}: {} places in {} KiB hold {}x{} or {}x{} and a window mode, {} ({} ms)", attempt, found,
        data_bytes / 1024, view_size >> 32, view_size & 0xFFFFFFFF, viewport_size >> 32, viewport_size & 0xFFFFFFFF,
        picked ? "one is the engine's output size" : "none stands out as the engine's output size", ms);

    if (picked) {
        const auto& c = candidates[*picked];
        SPDLOG_INFO("[SystemResolution] exe+0x{:x}: references {}/{}/{}, used together in {} places", c.address - base,
            c.fields[0], c.fields[1], c.fields[2], c.clusters);
        g_value.store(candidates[*picked].address, std::memory_order_release);
    }
}

} // namespace

void note_sizes(uint32_t view_width, uint32_t view_height, uint32_t viewport_width, uint32_t viewport_height) {
    if (view_width != 0 && view_height != 0) {
        g_view_size.store(static_cast<uint64_t>(view_width) << 32 | view_height, std::memory_order_relaxed);
    }
    g_viewport_size.store(static_cast<uint64_t>(viewport_width) << 32 | viewport_height, std::memory_order_relaxed);
}

void on_engine_tick(bool active, uint32_t width, uint32_t height) {
    static int32_t own[2]{}; // the engine's own size, put back when VR stops
    static bool held = false;
    static uint32_t writes = 0;

    const auto address = g_value.load(std::memory_order_acquire);
    if (address == 0) {
        static int attempts = 0;
        static std::chrono::steady_clock::time_point next{};
        const auto size = g_viewport_size.load(std::memory_order_relaxed);
        const auto now = std::chrono::steady_clock::now();
        if (!active || size == 0 || attempts >= MAX_SCANS || now < next || g_scanning.exchange(true)) {
            return;
        }

        // Later scans cover an engine that sets its size after the first views.
        next = now + std::chrono::seconds{5};
        const auto attempt = ++attempts;
        const auto view_size = g_view_size.load(std::memory_order_relaxed);
        std::thread{[view_size, size, attempt] {
            scan(view_size, size, attempt);
            g_scanning.store(false);
        }}.detach();
        return;
    }

    auto* const value = reinterpret_cast<int32_t*>(address);
    const int32_t wanted[2]{static_cast<int32_t>(width), static_cast<int32_t>(height)};

    if (!active || width == 0 || height == 0) {
        if (held && own[0] > 0 && own[1] > 0) {
            value[0] = own[0];
            value[1] = own[1];
            SPDLOG_INFO("[SystemResolution] VR is not running: put the engine's {}x{} back", own[0], own[1]);
        }
        held = false;
        return;
    }

    if (value[0] == wanted[0] && value[1] == wanted[1]) {
        return;
    }

    // Not ours: the engine's own size, now or after it changed it (a window or option change).
    if (!held || value[0] != own[0] || value[1] != own[1]) {
        SPDLOG_INFO("[SystemResolution] Engine output size {}x{} (window mode {}) -> {}x{}", value[0], value[1], value[2], wanted[0], wanted[1]);
    }
    own[0] = value[0];
    own[1] = value[1];
    value[0] = wanted[0];
    value[1] = wanted[1];
    held = true;

    if (++writes % 100 == 0) {
        SPDLOG_INFO("[SystemResolution] The engine took its size back {} times so far", writes - 1);
    }
}

} // namespace uevr::system_resolution
