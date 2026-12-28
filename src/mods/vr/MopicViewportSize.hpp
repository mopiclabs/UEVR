#pragma once

#include <cstdint>

// Mopic: the size of the game's viewport, as an engine with moved view options (MopicMovedViewOptions.hpp) sees it while
// it draws. Such an engine puts the finished picture in the middle of its viewport. UEVR makes the target wider but
// leaves the viewport at the window's size, so an eye of 2880 in a window of 3840 came out (3840 - 2880) / 2 = 480 to the
// right, with a black band at its left and its right side cut off. The right eye of the Native Stereo Fix has a target of
// its own size and was not moved.
//
// While VR runs, FViewport::GetSizeXY therefore answers with the area the eyes cover on every thread but the game's,
// where the picture is put together. The viewport's own fields and the game thread (window resizing, the game's own
// layout) keep the window's size.

namespace uevr::viewport_size {

// Game thread, for every view while the game draws. `engine_width` x `engine_height`: the viewport's size as the engine
// handed it to AdjustViewRect. Finds and hooks GetSizeXY, once.
void on_view(void* viewport, uint32_t engine_width, uint32_t engine_height);

// Game thread, before the engine's tick: the area the eyes cover. A zero size: the engine's own answer.
void on_engine_tick(uint32_t width, uint32_t height);

} // namespace uevr::viewport_size
