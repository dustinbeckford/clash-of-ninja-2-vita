// The Wii's Bluetooth adapter, as the game's own stack sees it over USB: it answers the
// set-up commands and never finds a remote. Players use GameCube controllers.
#include "../runtime.h"
#ifdef GCN_WII
#include "wii.h"
#include <cstring>

// One HCI command in, the events it causes out.
void bt_command(const uint8_t* cmd, uint32_t len, std::deque<std::vector<uint8_t>>& events) {
    if (len < 3) return;
    const uint16_t op = (uint16_t)(cmd[0] | cmd[1] << 8);
    std::vector<uint8_t> r;   // what follows the status
    static const uint8_t addr[6] = {0x11, 0x02, 0x19, 0x79, 0x00, 0xFF};
    switch (op) {
    case 0x0401:              // inquiry: started, then finished with nobody found
        events.push_back({0x0F, 4, 0, 1, cmd[0], cmd[1]});
        events.push_back({0x01, 1, 0});
        return;
    case 0x0405: case 0x0406: case 0x0409: case 0x040B: case 0x0411: case 0x0413: case 0x0419: case 0x041B: case 0x041D: case 0x0803:
        events.push_back({0x0F, 4, 0x02, 1, cmd[0], cmd[1]});   // about a connection there is not
        return;
    case 0x1001: r = {0x03, 0xA7, 0x40, 0x03, 0x0F, 0x00, 0x0E, 0x43}; break;                // versions
    case 0x1003: r = {0xFF, 0xFF, 0x8D, 0xFE, 0x9B, 0xF9, 0x00, 0x80}; break;                // features
    case 0x1005: r = {0x53, 0x01, 0x40, 0x0A, 0x00, 0x00, 0x00}; break;                      // buffer sizes
    case 0x1009: r.assign(addr, addr + 6); break;
    case 0x0C0D: r = {0xFF, 0x00, 0x00, 0x00}; break;                                        // stored keys: none
    case 0x0C12: case 0x0C11: r = {0x00, 0x00}; if (op == 0x0C11) r = {0x00}; break;
    case 0x0C14: r.assign(248, 0); break;                                                    // local name
    }
    std::vector<uint8_t> e = {0x0E, (uint8_t)(4 + r.size()), 1, cmd[0], cmd[1], 0};
    e.insert(e.end(), r.begin(), r.end());
    events.push_back(e);
}
#endif
