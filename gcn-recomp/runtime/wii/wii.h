// Wii support (gcn_add_game's WII option, which defines GCN_WII): what a Wii has that a
// GameCube does not. The rest of the hardware is the GameCube's at faster clocks.
#pragma once
#include <cstdint>
#include <deque>
#include <vector>
void wii_low_memory(const uint8_t* disc_header, uint32_t tv_mode);
// Hollywood's registers, 0xCD000000: the IPC to the ARM side, and the ones only kept.
uint32_t hollywood_read32(uint32_t off);
void hollywood_write32(uint32_t off, uint32_t v);
// The Bluetooth adapter: one HCI command in, the events it causes out.
void bt_command(const uint8_t* cmd, uint32_t len, std::deque<std::vector<uint8_t>>& events);
