#pragma once
#include "gx/render.h"

namespace gx {

struct VitaRenderStats { uint32_t draws = 0, copies = 0, textures = 0, programs = 0, kept = 0; double compile_ms = 0; };

const VitaRenderStats& render_vita_peek_stats();
void render_vita_init();
// Shows startup status until the first game frame reaches the display.
void render_vita_show_status(const char* phase, uint32_t progress, uint32_t shaders, uint32_t batches, uint32_t seconds);
// Small live frame/batch counter drawn over each displayed game frame.
void render_vita_show_hud(uint32_t presented, uint32_t batches);
// The settings page (settings.h) over the picture, premultiplied alpha, top line first; `changed` uploads it.
void render_vita_overlay(const uint32_t* px, bool changed);
// Full screen or the game's own shape, smoothed or in sharp dots.
void render_vita_set_picture(bool fill, bool sharp);
uint32_t render_vita_program_count();
// Draws a batch; true when it put a finished frame in the back buffer.
bool render_vita_execute(Batch& b);
// What was done since the last call.
VitaRenderStats render_vita_take_stats();

}  // namespace gx
