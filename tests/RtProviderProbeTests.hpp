#pragma once

// Mopic: FViewportInfo::get_rt_provider walks the first "virtual" of whatever it finds behind the viewport info. When
// that is data, or code that leaves its module, the walk must end instead of decoding memory that can't be read.
#include <windows.h>

#include <array>
#include <cstdint>
#include <iostream>

#include <spdlog/spdlog.h>

#include "sdk/FViewportInfo.hpp"

namespace rt_provider_probe_tests {
#pragma section(".mprobe", read, execute)
// mov rax, [rcx+8]; jmp rax: a virtual that goes where its object says
__declspec(allocate(".mprobe")) extern const uint8_t jump_to_member[] = {0x48, 0x8B, 0x41, 0x08, 0xFF, 0xE0, 0xCC, 0xCC};
// mov rax, [rcx+8]; ret: what GetViewportRenderTargetTexture compiles to
__declspec(allocate(".mprobe")) extern const uint8_t return_member[] = {0x48, 0x8B, 0x41, 0x08, 0xC3, 0xCC, 0xCC, 0xCC};
// The same jump as data, the way a table's neighbours look when they are read as code
inline uint8_t jump_in_data[] = {0x48, 0x8B, 0x41, 0x08, 0xFF, 0xE0, 0xCC, 0xCC};

struct Provider {
    const void* const* vtable;
    uintptr_t member;
};

// 0x500 bytes are searched
using Info = std::array<uintptr_t, 0x500 / sizeof(uintptr_t)>;

inline int run() {
    int failures{};
    const auto expect = [&](bool condition, const char* message) {
        if (!condition) { ++failures; std::cerr << "FAILED: " << message << '\n'; }
    };

    const auto level = spdlog::get_level();
    spdlog::set_level(spdlog::level::off);

    // A readable page with a reserved one behind it
    const auto pages = reinterpret_cast<uintptr_t>(VirtualAlloc(nullptr, 0x2000, MEM_RESERVE, PAGE_NOACCESS));
    expect(pages != 0 && VirtualAlloc(reinterpret_cast<void*>(pages), 0x1000, MEM_COMMIT, PAGE_READWRITE) != nullptr,
        "RT provider probe: test pages");
    const auto unreadable = pages + 0x1000;

    // A new texture for each call: the same one is not searched for again within 2 s.
    std::array<uintptr_t, 8> textures{};
    size_t next{};
    const auto search = [&](Info& info) {
        return reinterpret_cast<sdk::FViewportInfo*>(info.data())->get_rt_provider(
            reinterpret_cast<FRHITexture2D*>(&textures[next++]));
    };

    const void* const code_table[] = {jump_to_member};
    const void* const data_table[] = {jump_in_data};
    const void* const good_table[] = {return_member};
    Provider leaves_module{code_table, unreadable};
    Provider is_data{data_table, unreadable};
    Provider reaches_page_end{code_table, unreadable - 4};

    Info info{};
    info[0x90 / 8] = reinterpret_cast<uintptr_t>(&leaves_module);
    expect(search(info) == nullptr, "RT provider probe: a walk that leaves its module ends");

    info = {};
    info[0x90 / 8] = reinterpret_cast<uintptr_t>(&is_data);
    expect(search(info) == nullptr, "RT provider probe: a walk through data ends");

    // An instruction is read as 15 bytes, however short it is.
    info = {};
    info[0x90 / 8] = reinterpret_cast<uintptr_t>(&reaches_page_end);
    expect(search(info) == nullptr, "RT provider probe: a walk to the end of the readable memory ends");

    // The provider is still found behind them. Last, because the offset is kept from here on.
    std::array<uintptr_t, 8> resource{};
    resource[1] = reinterpret_cast<uintptr_t>(&textures[next]);
    Provider provider{good_table, reinterpret_cast<uintptr_t>(resource.data())};
    info = {};
    info[0x90 / 8] = reinterpret_cast<uintptr_t>(&leaves_module);
    info[0x98 / 8] = reinterpret_cast<uintptr_t>(&is_data);
    info[0xA0 / 8] = reinterpret_cast<uintptr_t>(&reaches_page_end);
    info[0xE8 / 8] = reinterpret_cast<uintptr_t>(&provider);
    expect(reinterpret_cast<uintptr_t>(search(info)) == reinterpret_cast<uintptr_t>(&provider), "RT provider probe: provider found");
    expect(sdk::FSlateResource::resource_offset == sizeof(void*), "RT provider probe: texture found in its resource");

    if (pages != 0) { VirtualFree(reinterpret_cast<void*>(pages), 0, MEM_RELEASE); }
    spdlog::set_level(level);
    return failures;
}
} // namespace rt_provider_probe_tests
