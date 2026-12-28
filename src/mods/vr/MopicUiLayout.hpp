#pragma once

#include <cstdint>

// Mopic: an engine that draws its UI into each view itself, on a 16:9 canvas as high as the view and centred on it. What
// sets the canvas is not known (FViewport::GetSizeXY is not it). An eye of 4:3 shows the middle of it only, so such an
// engine gets a 16:9 eye (MopicMovedViewOptions.hpp, on_present). Its r.InGameUI.FixedWidth / FixedHeight (0: the
// engine's choice) give the shape the UI is laid out for before it is stretched over the canvas; their size makes no
// difference. While VR runs, both are held at the eye's: the game's own layout in a 16:9 eye. In a 4:3 eye, where the
// size can't change, it keeps menus whole, drawn too wide. A value the user or the game set is left alone. Only engines
// with moved view options that have both variables.

namespace uevr::ui_layout {

// Game thread, before the engine's tick: the shape to hold. Not `active`: puts the engine's own choice back.
void on_engine_tick(bool active, uint32_t width, uint32_t height);

} // namespace uevr::ui_layout
