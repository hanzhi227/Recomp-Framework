// libScePad.dll (Sony's PlayStation controller library for Windows), for a game that reads DualShock 4 and DualSense
// controllers through it (FW_OPTIONAL += scepad, instead of translating the DLL).
//
// The DLL talks to the controllers over HID, which a Mac app doesn't have the Windows way; macOS' GameController
// framework reads them here (gamepad.m). Linking this file is also what keeps these controllers out of XInput, where
// Windows doesn't show them either: a game that reads both would see every button twice.
//
// The functions are the ones games have called so far, not all of the DLL's. Their arguments, results and structures are
// what the DLL's own code reads and writes.
#include "rt.h"
#include "gamepad.h"
#include "host/time.h"
#include <pthread.h>

#define SCE_PAD_ERROR_INVALID_ARG 0x80920001u
#define SCE_PAD_ERROR_INVALID_HANDLE 0x80920003u
#define SCE_PAD_ERROR_ALREADY_OPENED 0x80920004u
#define SCE_PAD_ERROR_NOT_INITIALIZED 0x80920005u
#define SCE_PAD_ERROR_INVALID_COLOR 0x80920006u
#define MAX_SAMPLES 64   // the most scePadRead can be asked for

typedef struct {
    uint32_t buttons;
    uint8_t sticks[4];
    uint8_t triggers[2];
    uint8_t reserved_a[2];
    float orientation[4];   // a quaternion
    float acceleration[3];   // in g
    float angular_velocity[3];
    uint8_t touch_count;
    uint8_t reserved_b[7];
    struct {
        uint16_t x;
        uint16_t y;
        uint8_t finger;
        uint8_t reserved[3];
    } touches[2];
    uint8_t connected;
    uint8_t reserved_c[3];
    uint64_t timestamp;   // microseconds
    uint8_t reserved_d[16];
    uint8_t connections;
    uint8_t reserved_e[15];
} PadSample;
_Static_assert(offsetof(PadSample, orientation) == 0x0c, "orientation");
_Static_assert(offsetof(PadSample, touch_count) == 0x34, "touch_count");
_Static_assert(offsetof(PadSample, touches) == 0x3c, "touches");
_Static_assert(offsetof(PadSample, connected) == 0x4c, "connected");
_Static_assert(offsetof(PadSample, timestamp) == 0x50, "timestamp");
_Static_assert(offsetof(PadSample, connections) == 0x68, "connections");
_Static_assert(sizeof(PadSample) == 0x78, "PadSample");

typedef struct {
    uint8_t red;
    uint8_t green;
    uint8_t blue;
} Color;

typedef struct {
    int open;
    int color_set;   // the game chose the light bar's color
    Color color;
    uint8_t connections;   // the connection whose light bar was set last
} User;
static User users[PLAYSTATION_SLOTS];
static pthread_mutex_t users_mutex = PTHREAD_MUTEX_INITIALIZER;
static int initialized;
static int particular_mode;

// before main, so before gamepad.m looks for controllers
__attribute__((constructor)) static void keep_playstation_controllers(void) {
    gamepad_playstation_apart();
}

// A handle is the user's number (1-4) in both of its low bytes: never 0, and not taken for a user number.
static int handle_of(int slot) {
    return (slot + 1) << 8 | (slot + 1);
}

// the slot of an open handle, or -1
static int slot_of(uint64_t handle) {
    for (int slot = 0; slot < PLAYSTATION_SLOTS; slot++)
        if (users[slot].open && (int)(uint32_t)handle == handle_of(slot))
            return slot;
    return -1;
}

// what every call that takes a handle checks first, in the DLL's order; 0: nothing wrong
static uint32_t call_error(int arguments_valid, int slot) {
    if (!initialized)
        return SCE_PAD_ERROR_NOT_INITIALIZED;
    if (!arguments_valid)
        return SCE_PAD_ERROR_INVALID_ARG;
    if (slot < 0)
        return SCE_PAD_ERROR_INVALID_HANDLE;
    return 0;
}

// The light bar until the game chooses a color: the DLL gives each DualShock 4 user one and turns a DualSense's off.
static Color default_color(int slot, int dualsense) {
    static const Color dualshock_colors[PLAYSTATION_SLOTS] = {
        { 0, 0, 0x40 }, { 0x40, 0, 0 }, { 0, 0x40, 0 }, { 0x20, 0, 0x20 }
    };
    return dualsense ? (Color){ 0, 0, 0 } : dualshock_colors[slot];
}

static void show_color(int slot, int dualsense) {
    User *user = &users[slot];
    Color color = user->color_set ? user->color : default_color(slot, dualsense);
    gamepad_playstation_light(slot, color.red, color.green, color.blue);
}

// a controller that just connected gets the light bar its user has
static void light_new_controller(int slot, const PlayStationState *state) {
    pthread_mutex_lock(&users_mutex);
    if (users[slot].connections != state->connections) {
        users[slot].connections = state->connections;
        show_color(slot, state->dualsense);
    }
    pthread_mutex_unlock(&users_mutex);
}

static void fill_sample(PadSample *sample, const PlayStationState *state, int connected) {
    *sample = (PadSample){ .sticks = { 0x80, 0x80, 0x80, 0x80 },
                           // at rest: the DLL reports this too until a game turns the motion sensors on
                           .orientation = { 0, 0, 0, 1 },
                           .acceleration = { 0, 1, 0 } };
    if (!connected)
        return;
    sample->buttons = state->buttons;
    if (!particular_mode)
        sample->buttons &= ~(uint32_t)(PS_SHARE | PS_HOME);   // the system's own buttons
    memcpy(sample->sticks, state->sticks, sizeof sample->sticks);
    memcpy(sample->triggers, state->triggers, sizeof sample->triggers);
    sample->touch_count = (uint8_t)state->touch_count;
    for (int i = 0; i < state->touch_count; i++) {
        sample->touches[i].x = state->touches[i].x;
        sample->touches[i].y = state->touches[i].y;
        sample->touches[i].finger = state->touches[i].finger;
    }
    sample->connected = 1;
    sample->timestamp = host_uptime_ns() / 1000;
    sample->connections = state->connections;
}

void I_libscepad_dll_scePadInit(CPU *c) {
    initialized = 1;
    RET(0);
}

// scePadOpen(user 1-4, type 0, index 0, NULL): a handle, whether or not a controller is connected
void I_libscepad_dll_scePadOpen(CPU *c) {
    int slot = (int)(uint32_t)A0 - 1;
    if (!initialized) {
        RET(SCE_PAD_ERROR_NOT_INITIALIZED);
        return;
    }
    if (slot < 0 || slot >= PLAYSTATION_SLOTS || (uint32_t)A1 || (uint32_t)A2) {
        RET(SCE_PAD_ERROR_INVALID_ARG);
        return;
    }
    if (users[slot].open) {
        RET(SCE_PAD_ERROR_ALREADY_OPENED);
        return;
    }
    users[slot].open = 1;
    RET(handle_of(slot));
}

// scePadRead(handle, samples, count): how many samples it wrote. The DLL returns what arrived since the last call;
// GameController only has the present state, so this is always one. A sample without a controller says so.
void I_libscepad_dll_scePadRead(CPU *c) {
    int slot = slot_of(A0);
    uint32_t error = call_error(A1 && (uint32_t)A2 - 1 < MAX_SAMPLES, slot);
    if (error) {
        RET(error);
        return;
    }
    PlayStationState state;
    int connected = gamepad_playstation_state(slot, &state);
    if (connected)
        light_new_controller(slot, &state);
    fill_sample(PTR(A1), &state, connected);
    RET(1);
}

enum { CONTROLLER_NONE, CONTROLLER_DUALSHOCK4, CONTROLLER_DUALSENSE };
// scePadGetControllerType(handle, int *type)
void I_libscepad_dll_scePadGetControllerType(CPU *c) {
    int slot = slot_of(A0);
    uint32_t error = call_error(A1 != 0, slot);
    if (error) {
        RET(error);
        return;
    }
    PlayStationState state;
    int type = CONTROLLER_NONE;
    if (gamepad_playstation_state(slot, &state))
        type = state.dualsense ? CONTROLLER_DUALSENSE : CONTROLLER_DUALSHOCK4;
    wr32(A1, (uint32_t)type);
    RET(0);
}

// scePadSetVibration(handle, { uint8_t large_motor, small_motor } *)
void I_libscepad_dll_scePadSetVibration(CPU *c) {
    int slot = slot_of(A0);
    uint32_t error = call_error(A1 != 0, slot);
    if (error) {
        RET(error);
        return;
    }
    gamepad_playstation_rumble(slot, rd8(A1), rd8(A1 + 1));
    RET(0);
}

// scePadSetVibrationMode(handle, mode): 1 plays a DualSense's haptics from audio, 2 has it take the two motor speeds
// a DualShock 4 does. Only the second exists here, and it is the one a game sets for rumble.
void I_libscepad_dll_scePadSetVibrationMode(CPU *c) {
    uint32_t mode = (uint32_t)A1;
    RET(call_error(mode == 1 || mode == 2, slot_of(A0)));
}

// scePadSetParticularMode(bool): the Share (Create) and PS buttons are reported to the game too
void I_libscepad_dll_scePadSetParticularMode(CPU *c) {
    if (!initialized) {
        RET(SCE_PAD_ERROR_NOT_INITIALIZED);
        return;
    }
    particular_mode = (uint8_t)A0;
    RET(0);
}

#define DARKEST_COLOR 13   // the DLL refuses a DualShock 4 color with every part below this
// scePadSetLightBar(handle, { uint8_t red, green, blue } *)
void I_libscepad_dll_scePadSetLightBar(CPU *c) {
    int slot = slot_of(A0);
    uint32_t error = call_error(A1 != 0, slot);
    if (error) {
        RET(error);
        return;
    }
    Color color = { rd8(A1), rd8(A1 + 1), rd8(A1 + 2) };
    PlayStationState state;
    int dualsense = gamepad_playstation_state(slot, &state) && state.dualsense;
    if (!dualsense && color.red < DARKEST_COLOR && color.green < DARKEST_COLOR && color.blue < DARKEST_COLOR) {
        RET(SCE_PAD_ERROR_INVALID_COLOR);
        return;
    }
    pthread_mutex_lock(&users_mutex);
    users[slot].color = color;
    users[slot].color_set = 1;
    show_color(slot, dualsense);
    pthread_mutex_unlock(&users_mutex);
    RET(0);
}

// scePadResetLightBar(handle)
void I_libscepad_dll_scePadResetLightBar(CPU *c) {
    int slot = slot_of(A0);
    uint32_t error = call_error(1, slot);
    if (error) {
        RET(error);
        return;
    }
    PlayStationState state;
    int dualsense = gamepad_playstation_state(slot, &state) && state.dualsense;
    pthread_mutex_lock(&users_mutex);
    users[slot].color_set = 0;
    show_color(slot, dualsense);
    pthread_mutex_unlock(&users_mutex);
    RET(0);
}
