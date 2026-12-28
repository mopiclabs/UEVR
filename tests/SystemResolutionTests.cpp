#include <cstdio>
#include <cstring>
#include <vector>

#include "mods/vr/MopicSystemResolution.hpp"

using namespace uevr::system_resolution;

namespace {
int failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAILED: %s\n", what);
        ++failures;
    }
}

constexpr uintptr_t CODE = 0x140001000;
constexpr uintptr_t DATA = 0x142000000;

void put_value(std::vector<uint8_t>& data, size_t at, int32_t x, int32_t y, int32_t mode) {
    const int32_t value[3]{x, y, mode};
    std::memcpy(data.data() + at, value, sizeof(value));
}

// mov eax, [rip + target]
void put_reference(std::vector<uint8_t>& code, size_t at, uintptr_t target) {
    code[at] = 0x8B;
    code[at + 1] = 0x05;
    const auto displacement = static_cast<int32_t>(static_cast<intptr_t>(target - (CODE + at + 6)));
    std::memcpy(code.data() + at + 2, &displacement, sizeof(displacement));
}
}

int main() {
    std::vector<uint8_t> data(0x400);
    put_value(data, 0x40, 3840, 2160, 1);  // the engine's
    put_value(data, 0x80, 3840, 2160, 7);  // no window mode
    put_value(data, 0xC0, 3840, 2160, 0);  // a size with a 0 behind it
    put_value(data, 0x100, 1920, 1080, 1); // another size

    std::vector<References> candidates{};
    find_values(data, DATA, 3840, 2160, candidates);
    check(candidates.size() == 2 && candidates[0].address == DATA + 0x40 && candidates[1].address == DATA + 0xC0, "finds the size with a window mode");

    std::vector<References> none{};
    find_values(data, DATA, 0, 0, none);
    check(none.empty() && !pick(none), "an unknown size finds nothing");

    std::vector<uint8_t> code(0x2000, 0x90);
    put_reference(code, 0x100, DATA + 0x40);
    put_reference(code, 0x120, DATA + 0x44);
    put_reference(code, 0x140, DATA + 0x48);
    put_reference(code, 0x800, DATA + 0xC0); // more references, but never the three together
    put_reference(code, 0x810, DATA + 0xC4);
    put_reference(code, 0x820, DATA + 0xC0);
    put_reference(code, 0x830, DATA + 0xC4);
    put_reference(code, 0x1800, DATA + 0xC8);
    put_reference(code, 0x1900, DATA + 0x41); // inside a field

    auto counted = candidates;
    count_references(code, CODE, counted);
    check(counted[0].fields[0] == 1 && counted[0].fields[1] == 1 && counted[0].fields[2] == 1 && counted[0].clusters == 1, "counts the engine's value");
    check(counted[1].fields[0] == 2 && counted[1].fields[1] == 2 && counted[1].fields[2] == 1 && counted[1].clusters == 0, "far apart is not together");
    check(pick(counted) == 0u, "takes the value whose fields are used together");

    put_reference(code, 0x840, DATA + 0xC8);
    counted = candidates;
    count_references(code, CODE, counted);
    check(!pick(counted), "two level candidates: takes neither");

    std::vector<uint8_t> pointer_code(0x100, 0x90);
    put_reference(pointer_code, 0x10, DATA + 0x40);
    counted = candidates;
    count_references(pointer_code, CODE, counted);
    check(pick(counted) == 0u, "the only one code refers to");

    counted = candidates;
    count_references(std::vector<uint8_t>(0x100, 0x90), CODE, counted);
    check(!pick(counted), "no code refers to any: takes none");

    if (failures == 0) {
        std::puts("system resolution tests passed");
    }
    return failures == 0 ? 0 : 1;
}
