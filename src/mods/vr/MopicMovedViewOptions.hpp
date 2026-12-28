#pragma once

#include <cstdint>

#include <sdk/FSceneView.hpp>

// Mopic: UE4 engines with extra fields in front of the view family in FSceneViewInitOptions (FINAL FANTASY VII REMAKE).
// Such an engine keeps view rectangles of its own beside AdjustViewRect's, sizes its picture by its own output size and
// puts the result in the middle of its viewport, so UEVR's double-wide target got one flat, window-sized picture and the
// Native Stereo Fix no eye pair. Recognised by the layout alone: the family lies behind the stock UE4 offset and there
// are no rectangles at the stock ones. Every other engine leaves on_view before anything here applies to it.
//
// The parts: MopicSceneViewRects.hpp (the rectangles), MopicSystemResolution.* (the output size), MopicViewportSize.*
// (the viewport), MopicUiLayout.* (the engine's own UI), MopicLeftOnlyPicture.hpp (movies in one eye). They are of use
// together only, hence one switch: VR_MopicMovedViewOptions. This file is what upstream's functions call.

namespace uevr::moved_view_options {

// Whether VR runs in an engine that has them, with the switch on.
bool active();

// AdjustViewRect: the viewport's size as the engine handed it in, and the rectangle it got back. For every view.
void on_adjust_view_rect_begin(uint32_t width, uint32_t height);
void on_adjust_view_rect_end(int32_t x, int32_t y, uint32_t width, uint32_t height);

// Right before the engine's FSceneView constructor. `view_rect` and `constrained_view_rect` (min x, min y, max x, max y)
// were read at the stock offsets; in such an engine all its rectangles and these two become the eye's.
void on_view(sdk::FSceneViewInitOptions* options, int32_t* view_rect, int32_t* constrained_view_rect);

// Game thread, before the engine's tick.
void on_engine_tick();

// Present thread, where automatic resolution changes the eye's size. The game's own UI lies on a 16:9 canvas as high as
// the eye (MopicUiLayout.hpp), so a 4:3 eye loses its sides, and Mopic's 16:9 panel stretches what is left. Two seconds
// after such an engine is recognised, its eye becomes 16:9 at the height it has. D3D12 on Mopic's display only.
void on_present();

// While on_present changes the size: the live rebuild that UE4 before 4.27 is kept from is allowed. For nothing else, so
// automatic resolution still does not step the eye there, and other engines stay as they were.
bool is_widening_eye();

} // namespace uevr::moved_view_options
