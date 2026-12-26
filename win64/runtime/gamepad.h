// PlayStation controllers apart from the XInput ones (gamepad.m), for a game that reads them through Sony's
// libScePad (optional/scepad.c). Without gamepad_playstation_apart they are XInput controllers like any other.
#pragma once
#include <stdint.h>

#define PLAYSTATION_SLOTS 4   // libScePad's users

enum {   // the button bits libScePad reports
    PS_SHARE = 0x000001,   // Create on a DualSense
    PS_L3 = 0x000002,
    PS_R3 = 0x000004,
    PS_OPTIONS = 0x000008,
    PS_UP = 0x000010,
    PS_RIGHT = 0x000020,
    PS_DOWN = 0x000040,
    PS_LEFT = 0x000080,
    PS_L2 = 0x000100,
    PS_R2 = 0x000200,
    PS_L1 = 0x000400,
    PS_R1 = 0x000800,
    PS_TRIANGLE = 0x001000,
    PS_CIRCLE = 0x002000,
    PS_CROSS = 0x004000,
    PS_SQUARE = 0x008000,
    PS_HOME = 0x010000,
    PS_TOUCHPAD = 0x100000,
};

typedef struct {
    uint16_t x;   // 0 (left) to 1919
    uint16_t y;   // 0 (top) to 1079
    uint8_t finger;
} PlayStationTouch;

typedef struct {
    int dualsense;   // 0: a DualShock 4
    uint8_t connections;   // how many controllers have connected in this slot so far
    uint32_t buttons;
    uint8_t sticks[4];   // left x, left y, right x, right y: 0 is left or up, 0x80 the centre, 0xff right or down
    uint8_t triggers[2];
    int touch_count;
    PlayStationTouch touches[2];
} PlayStationState;

// Keeps PlayStation controllers out of the XInput slots. Before gamepad_start.
void gamepad_playstation_apart(void);
// The rest is safe on any thread and does nothing for a slot without a controller.
int gamepad_playstation_state(int slot, PlayStationState *state);   // 0: no controller there
// The two motors, 0-255. To be repeated every frame while they run: they stop when the calls do (a game that hangs,
// or loads for long) and while the app is in the background.
void gamepad_playstation_rumble(int slot, uint8_t large, uint8_t small);
void gamepad_playstation_light(int slot, uint8_t red, uint8_t green, uint8_t blue);
