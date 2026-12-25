// What a game may leave out to run faster.
//
// Shadows. These games draw both fighters again, seen from the light, into a texture for each
// shadow, and they do it in every step of the game. Behind real time a picture is several steps
// (see catchup_limit), and only the shadows of the last one before the picture are ever seen.
//   0: as the game does it   1: once for each picture, which looks the same   2: no shadows
#include "game.h"
#include "runtime.h"
#include <cstdlib>
#ifdef GAME_SHADOW
#define SHADOW_OF_THE_GAME GAME_SHADOW
extern "C" void GAME_SHADOW(struct CPU* c);
#else
#define SHADOW_OF_THE_GAME [](struct CPU*) {}
#define GAME_LOOP 0
#endif
#ifndef GAME_OUTLINE_CALL
#define GAME_OUTLINE_CALL 0
#endif

int g_less_shadow = getenv("GCN_LESS_SHADOW") ? atoi(getenv("GCN_LESS_SHADOW")) : 1;

// The function that draws one shadow: r3 = the shadow (its first word: the list of what throws it), r4 = the figure it follows.
extern "C" int native_shadow(CPU* c) {
    static bool inside;
    if (inside) return 0;
    if (g_less_shadow == 1) {
        // The game's main loop: +60 the steps still to come before the picture is drawn, +56 how many pictures there were.
        // Steps ... 2 1, then the picture, then one more step (0) while it is shown.
        static uint32_t picture = ~0u;
        const uint32_t left = mem_r32(GAME_LOOP + 60), n = mem_r32(GAME_LOOP + 56);
        if (left > 1) return 1;
        if (left == 1) { picture = n; return 0; }
        return n == picture + 1;   // the next picture will have its own step again; without one before this picture the game is on time
    }
    // None: the shadow's texture still has to be made once, empty, and now and then again, as a new fight has new ones.
    static uint32_t seen[8], turn[8];
    const uint32_t s = c->r[3], list = mem_r32(s);
    uint32_t i = 0;
    while (i < 7 && seen[i] != s && seen[i]) i++;
    if (seen[i] != s) { seen[i] = s; turn[i] = 0; }
    if (turn[i]++ % 32) return 1;
    if (!c->r[4] && list) c->r[4] = mem_r32(list + 4);
    if (!c->r[4]) return 0;
    mem_w32(s, 0);
    inside = true; SHADOW_OF_THE_GAME(c); inside = false;
    mem_w32(s, list);
    return 1;
}

// Outlines. The black line round a fighter is the whole figure once more, a little larger and black. A picture is drawn in
// three passes (solid things, things with holes, glass), and Clash of Ninja draws the line in every one of them, on the
// same spots in the same solid black.   0: as the game does it   1: in the first pass only, which looks the same   2: no outlines
int g_less_outline = getenv("GCN_LESS_OUTLINE") ? atoi(getenv("GCN_LESS_OUTLINE")) : 1;

// The function that draws a figure in one colour: r3 = the figure, r4-r7 = red, green, blue, alpha, r8 = how it is laid on.
// Its caller for the outline keeps the pass in r30.
extern "C" int native_outline(CPU* c) {
#ifdef GAME_OUTLINE_PASS   // the game sets the colour itself just before, and only the outline is drawn from there
    return c->lr == GAME_OUTLINE_CALL && (g_less_outline == 2 || c->r[GAME_OUTLINE_PASS] != 0);
#endif
    if (c->lr != GAME_OUTLINE_CALL || c->r[7] != 0xFF || c->r[8]) return 0;
    return g_less_outline == 2 || c->r[30] != 0;
}
