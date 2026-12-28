#include <cstdio>
#include <cstring>
#include <vector>

#include "mods/vr/MopicLeftOnlyPicture.hpp"
#include "mods/vr/MopicSceneViewRects.hpp"

using namespace uevr::scene_view_rects;

namespace {
int failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAILED: %s\n", what);
        ++failures;
    }
}

void put(std::vector<uint8_t>& options, uint32_t offset, const Rect& rect) {
    std::memcpy(options.data() + offset, rect.data(), sizeof(rect));
}
}

int main() {
    constexpr Rect left{0, 0, 2880, 2160};
    constexpr Rect right{2880, 0, 5760, 2160};
    // A null pointer and a heap pointer, as a rectangle.
    constexpr Rect pointers{0, 0, 0x3FE00000, 0x13D};

    check(is_sane(left) && is_sane(right), "eye rectangles are sane");
    check(!is_sane(pointers) && !is_sane(Rect{}), "pointers and zeros are not");

    std::vector<uint8_t> stock(STOCK_UE4_FAMILY_OFFSET);
    put(stock, 0x90, left);
    put(stock, 0xA0, left);
    check(!find(stock, left), "the stock layout is never searched");

    std::vector<uint8_t> moved(0x100);
    put(moved, 0x90, pointers);
    put(moved, 0xA0, pointers);
    check(!find(moved, left), "no rectangle, no offset");

    // Two rectangles, both with the answer.
    put(moved, 0xE0, right);
    put(moved, 0xF0, right);
    auto layout = find(moved, right);
    check(layout && layout->first == 0xE0 && layout->count == 2 && layout->supplied == 0, "the moved pair is found");
    check(holds(moved, *layout, right) && match(moved, *layout, right) == 0, "a pair with the answer is left as it is");
    check(!find(moved, left), "only the supplied rectangle counts");
    check(!find(moved, pointers), "an insane supplied rectangle is refused");
    put(moved, 0xE0, pointers);
    check(!find(moved, right), "a rectangle alone is refused");
    check(!find(std::vector<uint8_t>(MAX_FAMILY_OFFSET + 8), left), "a family too far away is refused");

    // Three, the answer only in the last: the first two hold the size of the game's resolution option.
    constexpr Rect option{0, 0, 1920, 1080};
    constexpr Rect one{1065353216, 0, 0, 0}; // 1.0f, 0, 0, 0
    std::vector<uint8_t> three(0x100);
    put(three, 0xC0, one);
    put(three, 0xD0, option);
    put(three, 0xE0, option);
    put(three, 0xF0, left);
    layout = find(three, left);
    check(layout && layout->first == 0xD0 && layout->count == 3 && layout->supplied == 2, "the answer behind the engine's own size is found");

    put(three, 0xF0, right);
    check(holds(three, *layout, right), "the other eye at the same place");
    check(!holds(three, *layout, left) && !holds(three, *layout, Rect{}), "a view without the answer is refused");
    check(match(three, *layout, right) == 2, "the engine's own two are replaced");
    check(read(three, 0xD0) == right && read(three, 0xE0) == right && read(three, 0xF0) == right && read(three, 0xC0) == one, "and nothing else");

    put(three, 0xD0, pointers);
    check(!holds(three, *layout, right), "something else at the place is refused");

    // MopicLeftOnlyPicture.hpp, for the same engines.
    {
        using namespace uevr::left_only_picture;
        Eye dark{}, movie{}, credits{}, speck{};
        movie.fill(120);
        for (uint32_t i = 0; i < MIN_LIT; ++i) {
            credits[i * 7] = 200;
        }
        speck[5] = BLACK + 1;

        check(sample_position(0, 2880) == 120 && sample_position(GRID - 1, 2880) == 2760, "samples lie inside the eye");

        Decision decision{};
        check(!decision.observe(movie, movie) && !decision.observe(dark, dark) && !decision.observe(dark, movie), "a pair, a cut and a lit right eye are no movie");
        check(!decision.observe(movie, dark), "one look is not enough");
        check(decision.observe(credits, dark), "the second look starts it");
        check(decision.observe(dark, dark), "a black frame of the movie keeps it");
        for (uint32_t i = 1; i < END_LOOKS; ++i) {
            check(decision.observe(movie, speck), "the right eye's first frames do not end it");
        }
        check(decision.observe(movie, dark), "a black right eye starts the count again");
        for (uint32_t i = 1; i < END_LOOKS; ++i) {
            check(decision.observe(movie, movie) && decision.observe(dark, dark), "nor does a pair that has just begun, with a cut in it");
        }
        check(!decision.observe(movie, movie) && !decision.left_only(), "a right eye that stays ends it");
        check(!decision.observe(movie, dark) && decision.observe(movie, dark), "it starts again");
    }

    std::printf("%s\n", failures == 0 ? "scene view rects: all passed" : "scene view rects: failed");
    return failures == 0 ? 0 : 1;
}
