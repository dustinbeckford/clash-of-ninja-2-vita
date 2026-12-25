// What the Wii's system menu and IOS leave in low memory for a disc game.
#include "../runtime.h"
#ifdef GCN_WII
#include "wii.h"
#include <cstring>

// setting.txt, kept at 0x80003800 the way the console stores it (a rolling XOR).
static void setting_txt(uint32_t tv_mode, char region) {
    const char* area = region == 'J' ? "JPN" : region == 'K' ? "KOR" : tv_mode == 1 ? "EUR" : "USA";
    const char* video = tv_mode == 1 ? "PAL" : "NTSC";
    const char* game = region == 'J' ? "JP" : region == 'K' ? "KR" : tv_mode == 1 ? "EU" : "US";
    char text[0x100] = {};
    snprintf(text, sizeof(text), "AREA=%s\r\nMODEL=RVL-001(%s)\r\nDVD=0\r\nMPCH=0x7FFE\r\nCODE=LU\r\nSERNO=000000000\r\nVIDEO=%s\r\nGAME=%s\r\n",
             area, area, video, game);
    uint32_t key = 0x73B5DBFAu;
    for (int i = 0; i < 0x100; i++) {
        mem_w8(0x80003800 + i, (uint8_t)(text[i] ^ key));
        key = (key << 1) | (key >> 31);
    }
}

void wii_low_memory(const uint8_t* hdr, uint32_t tv_mode) {
    mem_w32(0x80000018, 0x5D1C9EA3);        // a Wii disc
    mem_w32(0x8000001C, 0);
    mem_w32(0x80000028, MEM1_SIZE);
    mem_w32(0x8000002C, 0x00000023);        // a retail console
    mem_w32(0x800000F0, MEM1_SIZE);
    mem_w32(0x800000F8, 243000000);         // bus clock
    mem_w32(0x800000FC, 729000000);         // cpu clock
    static const uint32_t words[][2] = {
        {0x3100, MEM1_SIZE}, {0x3104, MEM1_SIZE}, {0x3108, 0x81800000}, {0x310C, 0}, {0x3110, 0},
        {0x3118, MEM2_SIZE}, {0x311C, MEM2_SIZE}, {0x3120, 0x93600000}, {0x3124, 0x90000800}, {0x3128, 0x935E0000},
        {0x3130, 0x935E0000}, {0x3134, 0x93600000},   // the IPC buffers
        {0x3138, 0x00000011},                         // Hollywood revision
        {0x3140, 0x00381505}, {0x3144, 0x00030310},   // IOS56 and its date
        {0x3148, 0x93600000}, {0x314C, 0x93620000}, {0x3158, 0x0000FF16}, {0x315C, 0x80AD0113},
        {0x3188, 0x00381505},                         // the IOS the game asked for: the same
    };
    for (auto& w : words) mem_w32(0x80000000 | w[0], w[1]);
    memcpy(mem_ptr(0x80003180), hdr, 4);
    mem_w8(0x80003184, 0x80);
    mem_w8(0x8000319C, 0x80);
    setting_txt(tv_mode, (char)hdr[3]);
}
#endif
