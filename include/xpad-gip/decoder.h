#pragma once

#include <cstdint>
#include <cstddef>
#include <string>
#include <optional>

// GIP (Game Input Protocol) — used by Xbox One controllers
// Packet structure: 4-byte header + variable-length payload
//
// Header:
//   [0] command  [1] flags  [2-3] sequence + reserved
//
// For input reports (command 0x20):
//   Payload (example ~17 bytes):
//     [0]   report_id (0x20 = controller data)
//     [1-2] buttons (bitmask)
//     [3]   left trigger (0-1023, uint16 LE)
//     [4-5] right trigger (0-1023, uint16 LE)
//     [6-7] stick left X (sint16 LE)
//     [8-9] stick left Y (sint16 LE)
//     [10-11] stick right X (sint16 LE)
//     [12-13] stick right Y (sint16 LE)

constexpr size_t GIP_HEADER_SIZE = 4;
constexpr size_t GIP_PAYLOAD_OFFSET = GIP_HEADER_SIZE;

// Payload offsets (for serial protocol variant without report_id)
constexpr size_t GIP_BUTTONS = 0;        // bytes 0-1 (uint16 LE)
constexpr size_t GIP_LT = 2;             // bytes 2-3 (uint16 LE)
constexpr size_t GIP_RT = 4;             // bytes 4-5 (uint16 LE)
constexpr size_t GIP_LX = 6;             // bytes 6-7 (sint16 LE)
constexpr size_t GIP_LY = 8;             // bytes 8-9 (sint16 LE)
constexpr size_t GIP_RX = 10;            // bytes 10-11 (sint16 LE)
constexpr size_t GIP_RY = 12;            // bytes 12-13 (sint16 LE)

// Button bitmask positions in GIP payload (uint16 LE at offset GIP_BUTTONS)
constexpr uint16_t GIP_SYNC   = 1 << 0;
constexpr uint16_t GIP_MENU   = 1 << 1;
constexpr uint16_t GIP_VIEW   = 1 << 2;
constexpr uint16_t GIP_A      = 1 << 4;
constexpr uint16_t GIP_B      = 1 << 5;
constexpr uint16_t GIP_X      = 1 << 6;
constexpr uint16_t GIP_Y      = 1 << 7;
constexpr uint16_t GIP_DPAD_UP    = 1 << 8;
constexpr uint16_t GIP_DPAD_DOWN  = 1 << 9;
constexpr uint16_t GIP_DPAD_LEFT  = 1 << 10;
constexpr uint16_t GIP_DPAD_RIGHT = 1 << 11;
constexpr uint16_t GIP_LB     = 1 << 13;
constexpr uint16_t GIP_RB     = 1 << 14;
constexpr uint16_t GIP_LS     = 1 << 15;
constexpr uint16_t GIP_RS     = 1 << 3;

struct GipButtonState {
    bool sync, menu, view, a, b, x, y;
    bool dpad_up, dpad_down, dpad_left, dpad_right;
    bool lb, rb, ls, rs;
};

struct GipAnalogState {
    uint16_t lt;        // 0-1023
    uint16_t rt;        // 0-1023
    int16_t lx, ly;     // -32768 to 32767
    int16_t rx, ry;
};

struct GipReport {
    GipButtonState buttons;
    GipAnalogState analogs;
    uint8_t command;
    uint16_t sequence;

    std::string to_json() const;
};

class GipDecoder {
public:
    // Decode a raw GIP packet (header + payload) into a structured report.
    // Returns std::nullopt if the packet is not a valid input report.
    std::optional<GipReport> decode(const uint8_t* data, size_t len) const;

    // Normalize a trigger value (0-1023) to float 0.0-1.0
    static float trigger_norm(uint16_t raw) { return raw / 1023.0f; }

    // Normalize a stick value (-32768 to 32767) to float -1.0 to 1.0
    static float stick_norm(int16_t raw) { return raw / 32767.0f; }
};
