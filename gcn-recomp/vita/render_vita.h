#pragma once
#include "gx/render.h"

namespace gx {

struct VitaRenderStats { uint32_t draws = 0, copies = 0, textures = 0, programs = 0; double compile_ms = 0; };

void render_vita_init();
// Draws a batch; true when it put a finished frame in the back buffer.
bool render_vita_execute(Batch& b);
// What was done since the last call.
VitaRenderStats render_vita_take_stats();

}  // namespace gx
