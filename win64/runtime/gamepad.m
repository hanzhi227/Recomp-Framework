// Game controllers for XInput, on Apple's GameController framework (Xbox, PlayStation, Switch Pro and MFi
// controllers, wired or Bluetooth). Up to four controllers take the XInput slots 0-3 in connection order.
// Buttons and axes are mapped to the Xbox layout XInput reports; rumble goes through CoreHaptics.
// PlayStation controllers have slots of their own when a game asks for that (gamepad.h; the second half of this file).
#import <GameController/GameController.h>
#import <CoreHaptics/CoreHaptics.h>
#include "rt.h"
#include "gamepad.h"
#include <pthread.h>
#include <stdatomic.h>

enum {   // XINPUT_GAMEPAD buttons
    XB_UP = 0x0001,
    XB_DOWN = 0x0002,
    XB_LEFT = 0x0004,
    XB_RIGHT = 0x0008,
    XB_START = 0x0010,
    XB_BACK = 0x0020,
    XB_LTHUMB = 0x0040,
    XB_RTHUMB = 0x0080,
    XB_LSHOULDER = 0x0100,
    XB_RSHOULDER = 0x0200,
    XB_GUIDE = 0x0400,
    XB_A = 0x1000,
    XB_B = 0x2000,
    XB_X = 0x4000,
    XB_Y = 0x8000,
};

typedef struct {
    GCController *controller;
    CHHapticEngine *engine;
    id<CHHapticAdvancedPatternPlayer> player;
    float rumble;   // the intensity playing now, 0-1
    uint32_t packet_number;   // XINPUT_STATE.dwPacketNumber: changes whenever the state does
    uint8_t last_state[12];   // XINPUT_GAMEPAD as last reported
} Pad;
#define MAX_PADS 4   // XInput's user slots
static Pad pads[MAX_PADS];
static pthread_mutex_t pads_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t start_once = PTHREAD_ONCE_INIT;

// Windows tells programs about new devices with WM_DEVICECHANGE (DBT_DEVNODES_CHANGED), and games rescan
// XInput when they get it: send it to the game's window on every connect and disconnect.
#define WM_DEVICECHANGE 0x0219
#define DBT_DEVNODES_CHANGED 0x0007
extern uint64_t rt_last_surface_hwnd;
void win_from_cocoa(uint64_t h, uint32_t msg, uint64_t wp, uint64_t lp);
static atomic_int change_pending;   // a change seen before the game window existed
static void device_change(void) {
    if (rt_last_surface_hwnd) {
        change_pending = 0;
        win_from_cocoa(rt_last_surface_hwnd, WM_DEVICECHANGE, DBT_DEVNODES_CHANGED, 0);
    } else
        change_pending = 1;
}
static int playstation_connected(GCController *controller);
static int playstation_disconnected(GCController *controller);
static void playstation_watch_app(void);
static void controller_connected(GCController *controller) {
    if (playstation_connected(controller)) {
        device_change();
        return;
    }
    pthread_mutex_lock(&pads_mutex);
    int slot = -1;
    for (int i = 0; i < MAX_PADS; i++)
        if (pads[i].controller == controller)
            slot = i;
    for (int i = 0; slot < 0 && i < MAX_PADS; i++)
        if (!pads[i].controller)
            slot = i;
    if (slot >= 0 && !pads[slot].controller && controller.extendedGamepad) {
        pads[slot] = (Pad){ .controller = controller };
        controller.playerIndex = (GCControllerPlayerIndex)slot;
        rt_log("[gamepad] %s connected as player %d\n", controller.vendorName.UTF8String ?: "controller", slot + 1);
    }
    pthread_mutex_unlock(&pads_mutex);
    device_change();
}
static void controller_disconnected(GCController *controller) {
    if (playstation_disconnected(controller)) {
        device_change();
        return;
    }
    pthread_mutex_lock(&pads_mutex);
    for (int i = 0; i < MAX_PADS; i++)
        if (pads[i].controller == controller) {
            [pads[i].engine stopWithCompletionHandler:nil];
            pads[i] = (Pad){ 0 };
            rt_log("[gamepad] player %d disconnected\n", i + 1);
        }
    pthread_mutex_unlock(&pads_mutex);
    device_change();
}
static void start_watching(void) {
    dispatch_block_t setup = ^{
        // keep reading controllers while another app is in front (the game polls; macOS would drop input)
        GCController.shouldMonitorBackgroundEvents = YES;
        NSNotificationCenter *notifications = NSNotificationCenter.defaultCenter;
        [notifications addObserverForName:GCControllerDidConnectNotification
                                   object:nil
                                    queue:nil
                               usingBlock:^(NSNotification *notification) {
                                   controller_connected(notification.object);
                               }];
        [notifications addObserverForName:GCControllerDidDisconnectNotification
                                   object:nil
                                    queue:nil
                               usingBlock:^(NSNotification *notification) {
                                   controller_disconnected(notification.object);
                               }];
        playstation_watch_app();
        for (GCController *controller in GCController.controllers)
            controller_connected(controller);
    };
    if ([NSThread isMainThread])
        setup();
    else
        dispatch_async(dispatch_get_main_queue(), setup);
}

static int16_t thumbstick_axis(float value) {
    value = value < -1 ? -1 : value > 1 ? 1 : value;
    return (int16_t)(value < 0 ? value * 32768.0f : value * 32767.0f);
}

// XINPUT_STATE: dwPacketNumber +0, wButtons +4, bLeftTrigger +6, bRightTrigger +7, sThumbLX/LY/RX/RY +8..+14
void gamepad_start(void) {   // cocoa.c, at app start (main thread)
    pthread_once(&start_once, start_watching);
}

int gamepad_state(int user, uint8_t out[16], int guide) {
    pthread_once(&start_once, start_watching);
    if (change_pending && rt_last_surface_hwnd)
        device_change();
    if (user < 0 || user >= MAX_PADS)
        return 0;
    pthread_mutex_lock(&pads_mutex);
    Pad *pad = &pads[user];
    GCExtendedGamepad *gamepad = pad->controller.extendedGamepad;
    if (!gamepad) {
        pthread_mutex_unlock(&pads_mutex);
        return 0;
    }
    uint16_t buttons = 0;
    if (gamepad.dpad.up.pressed)
        buttons |= XB_UP;
    if (gamepad.dpad.down.pressed)
        buttons |= XB_DOWN;
    if (gamepad.dpad.left.pressed)
        buttons |= XB_LEFT;
    if (gamepad.dpad.right.pressed)
        buttons |= XB_RIGHT;
    if (gamepad.buttonMenu.pressed)
        buttons |= XB_START;   // Xbox Menu, PlayStation Options, Switch +
    if (gamepad.buttonOptions.pressed)
        buttons |= XB_BACK;   // Xbox View, PlayStation Share/Create, Switch -
    if (gamepad.leftThumbstickButton.pressed)
        buttons |= XB_LTHUMB;
    if (gamepad.rightThumbstickButton.pressed)
        buttons |= XB_RTHUMB;
    if (gamepad.leftShoulder.pressed)
        buttons |= XB_LSHOULDER;
    if (gamepad.rightShoulder.pressed)
        buttons |= XB_RSHOULDER;
    if (guide && gamepad.buttonHome.pressed)
        buttons |= XB_GUIDE;
    if (gamepad.buttonA.pressed)
        buttons |= XB_A;   // bottom face button (Cross on PlayStation)
    if (gamepad.buttonB.pressed)
        buttons |= XB_B;
    if (gamepad.buttonX.pressed)
        buttons |= XB_X;
    if (gamepad.buttonY.pressed)
        buttons |= XB_Y;
    uint8_t state[12];
    memcpy(state, &buttons, 2);
    state[2] = (uint8_t)(gamepad.leftTrigger.value * 255.0f + 0.5f);
    state[3] = (uint8_t)(gamepad.rightTrigger.value * 255.0f + 0.5f);
    int16_t thumbsticks[4] = { thumbstick_axis(gamepad.leftThumbstick.xAxis.value),
                               thumbstick_axis(gamepad.leftThumbstick.yAxis.value),
                               thumbstick_axis(gamepad.rightThumbstick.xAxis.value),
                               thumbstick_axis(gamepad.rightThumbstick.yAxis.value) };
    memcpy(state + 4, thumbsticks, 8);
    if (memcmp(state, pad->last_state, sizeof state)) {   // the packet number changes with the state
        memcpy(pad->last_state, state, sizeof state);
        pad->packet_number++;
    }
    memcpy(out, &pad->packet_number, 4);
    memcpy(out + 4, state, 12);
    pthread_mutex_unlock(&pads_mutex);
    return 1;
}

int gamepad_connected(int user) {
    pthread_once(&start_once, start_watching);
    if (change_pending && rt_last_surface_hwnd)
        device_change();
    if (user < 0 || user >= MAX_PADS)
        return 0;
    pthread_mutex_lock(&pads_mutex);
    int connected = pads[user].controller.extendedGamepad != nil;
    pthread_mutex_unlock(&pads_mutex);
    return connected;
}

// XInputSetState: the two motors (0-65535) become one haptic intensity, played as a continuous event whose
// intensity follows the game's requests.
//
// RT_HAPTICS turns the CoreHaptics side off, which some Macs need: with a controller connected, a live haptic
// client can send gamecontrollerd into a busy loop at ~190% CPU on two threads, and the game loses more frames the
// longer it runs (measured: 70 -> under 20 fps while the daemon climbed 100 -> 190%; frame time 5.3 -> 9.9 ms).
// The engine alone measured harmless (~6%); it is the continuous pattern player below that the daemon churns on.
// RT_HAPTICS=off never touches CoreHaptics: pad input works, rumble does not.
static int haptics_off(void) {
    const char *mode = getenv("RT_HAPTICS");
    return mode && !strcmp(mode, "off");
}
static void rumble_locked(Pad *pad, float level) {
    if (!pad->controller.haptics)
        return;
    if (!pad->engine) {
        pad->engine = [pad->controller.haptics createEngineWithLocality:GCHapticsLocalityDefault];
        if (!pad->engine)
            return;
        pad->engine.playsHapticsOnly = YES;
        pad->engine.autoShutdownEnabled = NO;
        NSError *error = nil;
        if (![pad->engine startAndReturnError:&error]) {
            pad->engine = nil;
            return;
        }
        CHHapticEvent *event =
            [[CHHapticEvent alloc] initWithEventType:CHHapticEventTypeHapticContinuous
                                          parameters:@[ [[CHHapticEventParameter alloc]
                                                         initWithParameterID:CHHapticEventParameterIDHapticIntensity
                                                                       value:1.0f] ]
                                        relativeTime:0
                                            duration:3600];
        CHHapticPattern *pattern = [[CHHapticPattern alloc] initWithEvents:@[ event ] parameters:@[] error:&error];
        pad->player = pattern ? [pad->engine createAdvancedPlayerWithPattern:pattern error:&error] : nil;
        if (!pad->player) {
            [pad->engine stopWithCompletionHandler:nil];
            pad->engine = nil;
            return;
        }
    }
    if (level == pad->rumble)
        return;
    NSError *error = nil;
    if (level <= 0) {
        [pad->player pauseAtTime:CHHapticTimeImmediate error:&error];
    } else {
        CHHapticDynamicParameter *intensity =
            [[CHHapticDynamicParameter alloc] initWithParameterID:CHHapticDynamicParameterIDHapticIntensityControl
                                                            value:level
                                                     relativeTime:0];
        [pad->player sendParameters:@[ intensity ] atTime:CHHapticTimeImmediate error:&error];
        if (pad->rumble <= 0) {
            if (pad->player.isMuted)
                pad->player.isMuted = NO;
            if (![pad->player resumeAtTime:CHHapticTimeImmediate error:&error])
                [pad->player startAtTime:CHHapticTimeImmediate error:&error];
        }
    }
    pad->rumble = level;
}
int gamepad_rumble(int user, uint16_t left, uint16_t right) {
    pthread_once(&start_once, start_watching);
    if (user < 0 || user >= MAX_PADS)
        return 0;
    pthread_mutex_lock(&pads_mutex);
    Pad *pad = &pads[user];
    int ok = pad->controller.extendedGamepad != nil;
    if (ok && !haptics_off()) {   // off: the pad is still reported as connected, only the haptics are skipped
        float level = (float)(left > right ? left : right) / 65535.0f;
        @try {
            rumble_locked(pad, level);
        } @catch (NSException *exception) {
        }
    }
    pthread_mutex_unlock(&pads_mutex);
    return ok;
}

// XINPUT_BATTERY_INFORMATION { BatteryType, BatteryLevel }
enum { BATTERY_TYPE_WIRED = 1, BATTERY_TYPE_ALKALINE = 2 };
enum { BATTERY_LEVEL_EMPTY, BATTERY_LEVEL_LOW, BATTERY_LEVEL_MEDIUM, BATTERY_LEVEL_FULL };
static uint8_t battery_level(float charge) {
    if (charge < 0.05f)
        return BATTERY_LEVEL_EMPTY;
    if (charge < 0.35f)
        return BATTERY_LEVEL_LOW;
    if (charge < 0.7f)
        return BATTERY_LEVEL_MEDIUM;
    return BATTERY_LEVEL_FULL;
}
void gamepad_battery(int user, uint8_t *type, uint8_t *level) {
    *type = BATTERY_TYPE_WIRED;
    *level = BATTERY_LEVEL_FULL;
    pthread_mutex_lock(&pads_mutex);
    GCDeviceBattery *battery = (user >= 0 && user < MAX_PADS) ? pads[user].controller.battery : nil;
    if (battery && battery.batteryState != GCDeviceBatteryStateUnknown &&
        battery.batteryState != GCDeviceBatteryStateFull) {
        *type = BATTERY_TYPE_ALKALINE;   // any battery
        *level = battery_level(battery.batteryLevel);
    }
    pthread_mutex_unlock(&pads_mutex);
}

// ---------------- PlayStation controllers apart from XInput (gamepad.h) ----------------

enum { LARGE_MOTOR, SMALL_MOTOR, MOTORS };
typedef struct {
    CHHapticEngine *engine;
    id<CHHapticPatternPlayer> player;   // nil while the motor is still
    uint8_t level;   // what it plays now
    uint64_t retry_at;   // after a failed start, in nanoseconds of uptime
} Motor;
typedef struct {
    GCController *controller;
    int dualsense;
    uint8_t connections;
    uint8_t wanted[MOTORS];   // the levels the game asked for last
    uint64_t asked_at;   // and when, in nanoseconds of uptime
    int watched;   // stop_forgotten_rumble is due
} PlayStationPad;
static PlayStationPad playstation_pads[PLAYSTATION_SLOTS];   // under pads_mutex
static Motor motors[PLAYSTATION_SLOTS][MOTORS];   // touched on output_queue only
static int playstation_apart;
static atomic_int app_in_background;
// Rumble and light run here, in order: starting a haptic engine takes too long for the game's frame.
static dispatch_queue_t output_queue;

void gamepad_playstation_apart(void) {
    playstation_apart = 1;
    output_queue = dispatch_queue_create("gamepad output", DISPATCH_QUEUE_SERIAL);
}

// ---- rumble (output_queue) ----

static void motor_shut_down(Motor *motor) {
    motor->engine.stoppedHandler = ^(CHHapticEngineStoppedReason reason) {
    };
    [motor->engine stopWithCompletionHandler:nil];
    *motor = (Motor){ 0 };
}

static int motor_start_engine(Motor *motor, GCController *controller, GCHapticsLocality locality) {
    CHHapticEngine *engine = [controller.haptics createEngineWithLocality:locality];
    engine.playsHapticsOnly = YES;
    engine.autoShutdownEnabled = NO;
    // The system stops engines by itself, on sleep for example. The next level the game asks for starts a new one.
    __weak CHHapticEngine *this_engine = engine;
    dispatch_block_t forget = ^{
        dispatch_async(output_queue, ^{
            if (motor->engine && motor->engine == this_engine)
                *motor = (Motor){ 0 };
        });
    };
    engine.stoppedHandler = ^(CHHapticEngineStoppedReason reason) {
        forget();
    };
    engine.resetHandler = forget;
    if (![engine startAndReturnError:nil])
        return 0;
    motor->engine = engine;
    return 1;
}

static CHHapticDynamicParameter *motor_intensity(uint8_t level) {
    return [[CHHapticDynamicParameter alloc] initWithParameterID:CHHapticDynamicParameterIDHapticIntensityControl
                                                           value:level / 255.0f
                                                    relativeTime:0];
}

// A plain player: macOS 27.2's gamecontrollerd drops the connection of a client that makes an advanced one.
static id<CHHapticPatternPlayer> motor_play(CHHapticEngine *engine, uint8_t level) {
    CHHapticEventParameter *full = [[CHHapticEventParameter alloc]
        initWithParameterID:CHHapticEventParameterIDHapticIntensity
                      value:1.0f];
    CHHapticEvent *event = [[CHHapticEvent alloc] initWithEventType:CHHapticEventTypeHapticContinuous
                                                         parameters:@[ full ]
                                                       relativeTime:0
                                                           duration:GCHapticDurationInfinite];
    // the level is part of the pattern: sent after the start, the motor would jump to full strength first
    CHHapticPattern *pattern = [[CHHapticPattern alloc] initWithEvents:@[ event ]
                                                            parameters:@[ motor_intensity(level) ]
                                                                 error:nil];
    id<CHHapticPatternPlayer> player = pattern ? [engine createPlayerWithPattern:pattern error:nil] : nil;
    return [player startAtTime:CHHapticTimeImmediate error:nil] ? player : nil;
}

static void motor_set(Motor *motor, GCController *controller, GCHapticsLocality locality, uint8_t level) {
    if (level == motor->level)
        return;
    int ok;
    if (!level) {
        // stopped, not paused: a paused player keeps gamecontrollerd busy (see RT_HAPTICS above)
        ok = [motor->player stopAtTime:CHHapticTimeImmediate error:nil];
        motor->player = nil;
    } else if (motor->player) {
        ok = [motor->player sendParameters:@[ motor_intensity(level) ] atTime:CHHapticTimeImmediate error:nil];
    } else {
        uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (now < motor->retry_at)
            return;
        if (motor->engine || motor_start_engine(motor, controller, locality))
            motor->player = motor_play(motor->engine, level);
        if (!motor->player) {
            rt_log("[gamepad] vibration did not start (%s)\n", locality.UTF8String);
            motor_shut_down(motor);
            motor->retry_at = now + NSEC_PER_SEC;   // not a new engine for every level of a rumble
            return;
        }
        ok = 1;
    }
    if (ok)
        motor->level = level;
    else
        motor_shut_down(motor);   // the next level the game asks for tries again with a new engine
}

static void apply_rumble(int slot) {
    pthread_mutex_lock(&pads_mutex);
    GCController *controller = playstation_pads[slot].controller;
    uint8_t large = playstation_pads[slot].wanted[LARGE_MOTOR];
    uint8_t small = playstation_pads[slot].wanted[SMALL_MOTOR];
    pthread_mutex_unlock(&pads_mutex);
    if (!controller.haptics)
        return;
    if (app_in_background)
        large = small = 0;
    NSSet<GCHapticsLocality> *localities = controller.haptics.supportedLocalities;
    @try {
        if ([localities containsObject:GCHapticsLocalityLeftHandle] &&
            [localities containsObject:GCHapticsLocalityRightHandle]) {
            motor_set(&motors[slot][LARGE_MOTOR], controller, GCHapticsLocalityLeftHandle, large);
            motor_set(&motors[slot][SMALL_MOTOR], controller, GCHapticsLocalityRightHandle, small);
        } else {
            motor_set(&motors[slot][LARGE_MOTOR], controller, GCHapticsLocalityDefault, large > small ? large : small);
        }
    } @catch (NSException *exception) {
    }
}

#define RUMBLE_TIMEOUT NSEC_PER_SEC
static void watch_rumble(int slot);
static void stop_forgotten_rumble(int slot) {
    pthread_mutex_lock(&pads_mutex);
    PlayStationPad *pad = &playstation_pads[slot];
    int running = pad->wanted[LARGE_MOTOR] || pad->wanted[SMALL_MOTOR];
    int forgotten = running && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - pad->asked_at >= RUMBLE_TIMEOUT;
    if (forgotten)
        pad->wanted[LARGE_MOTOR] = pad->wanted[SMALL_MOTOR] = 0;
    pad->watched = running && !forgotten;
    int watch_again = pad->watched;
    pthread_mutex_unlock(&pads_mutex);
    if (forgotten)
        apply_rumble(slot);
    if (watch_again)
        watch_rumble(slot);
}
static void watch_rumble(int slot) {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, RUMBLE_TIMEOUT), output_queue, ^{
        stop_forgotten_rumble(slot);
    });
}

static void shut_down_motors(int slot) {
    for (int i = 0; i < MOTORS; i++)
        motor_shut_down(&motors[slot][i]);
}

static void shut_down_all_motors(void) {
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    dispatch_async(output_queue, ^{
        for (int slot = 0; slot < PLAYSTATION_SLOTS; slot++)
            shut_down_motors(slot);
        dispatch_semaphore_signal(done);
    });
    // a haptics service that doesn't answer must not keep the game from quitting
    dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC / 2));
}

void gamepad_playstation_rumble(int slot, uint8_t large, uint8_t small) {
    if (slot < 0 || slot >= PLAYSTATION_SLOTS || haptics_off())
        return;
    pthread_mutex_lock(&pads_mutex);
    PlayStationPad *pad = &playstation_pads[slot];
    if (pad->controller) {
        int changed = pad->wanted[LARGE_MOTOR] != large || pad->wanted[SMALL_MOTOR] != small;
        pad->wanted[LARGE_MOTOR] = large;
        pad->wanted[SMALL_MOTOR] = small;
        pad->asked_at = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (changed)
            dispatch_async(output_queue, ^{
                apply_rumble(slot);
            });
        if ((large || small) && !pad->watched) {
            pad->watched = 1;
            watch_rumble(slot);
        }
    }
    pthread_mutex_unlock(&pads_mutex);
}

// ---- connection ----

static void playstation_app_active(int active) {
    app_in_background = !active;
    for (int slot = 0; slot < PLAYSTATION_SLOTS; slot++)
        dispatch_async(output_queue, ^{
            apply_rumble(slot);
        });
}
static void playstation_watch_app(void) {
    if (!playstation_apart)
        return;
    NSNotificationCenter *notifications = NSNotificationCenter.defaultCenter;
    // AppKit's notifications by name: this file is also built for iOS, which has no AppKit
    [notifications addObserverForName:@"NSApplicationDidResignActiveNotification"
                               object:nil
                                queue:nil
                           usingBlock:^(NSNotification *notification) {
                               playstation_app_active(0);
                           }];
    [notifications addObserverForName:@"NSApplicationDidBecomeActiveNotification"
                               object:nil
                                queue:nil
                           usingBlock:^(NSNotification *notification) {
                               playstation_app_active(1);
                           }];
    atexit(shut_down_all_motors);
}

// Returns 0 for a controller that belongs in an XInput slot.
static int playstation_connected(GCController *controller) {
    if (!playstation_apart || !controller.extendedGamepad)
        return 0;
    int dualsense = [controller.productCategory hasPrefix:GCProductCategoryDualSense];
    int dualshock = [controller.productCategory isEqualToString:GCProductCategoryDualShock4];
    if (!dualsense && !dualshock)
        return 0;
    pthread_mutex_lock(&pads_mutex);
    int slot = -1;
    int known = 0;
    for (int i = PLAYSTATION_SLOTS - 1; i >= 0; i--) {
        if (playstation_pads[i].controller == controller)
            known = 1;
        if (!playstation_pads[i].controller)
            slot = i;
    }
    if (!known && slot >= 0) {
        PlayStationPad *pad = &playstation_pads[slot];
        pad->controller = controller;
        pad->dualsense = dualsense;
        pad->connections++;
        controller.playerIndex = (GCControllerPlayerIndex)slot;
        rt_log("[gamepad] %s connected as PlayStation user %d\n", controller.productCategory.UTF8String, slot + 1);
    }
    pthread_mutex_unlock(&pads_mutex);
    return 1;
}

static int playstation_disconnected(GCController *controller) {
    int found = 0;
    pthread_mutex_lock(&pads_mutex);
    for (int slot = 0; slot < PLAYSTATION_SLOTS; slot++) {
        PlayStationPad *pad = &playstation_pads[slot];
        if (!controller || pad->controller != controller)
            continue;
        found = 1;
        pad->controller = nil;
        pad->wanted[LARGE_MOTOR] = pad->wanted[SMALL_MOTOR] = 0;
        dispatch_async(output_queue, ^{
            shut_down_motors(slot);
        });
        rt_log("[gamepad] PlayStation user %d disconnected\n", slot + 1);
    }
    pthread_mutex_unlock(&pads_mutex);
    return found;
}

// ---- state ----

static uint32_t playstation_buttons(GCExtendedGamepad *gamepad) {
    uint32_t buttons = 0;
    if (gamepad.buttonOptions.pressed)
        buttons |= PS_SHARE;
    if (gamepad.leftThumbstickButton.pressed)
        buttons |= PS_L3;
    if (gamepad.rightThumbstickButton.pressed)
        buttons |= PS_R3;
    if (gamepad.buttonMenu.pressed)
        buttons |= PS_OPTIONS;
    if (gamepad.dpad.up.pressed)
        buttons |= PS_UP;
    if (gamepad.dpad.right.pressed)
        buttons |= PS_RIGHT;
    if (gamepad.dpad.down.pressed)
        buttons |= PS_DOWN;
    if (gamepad.dpad.left.pressed)
        buttons |= PS_LEFT;
    if (gamepad.leftShoulder.pressed)
        buttons |= PS_L1;
    if (gamepad.rightShoulder.pressed)
        buttons |= PS_R1;
    if (gamepad.buttonY.pressed)
        buttons |= PS_TRIANGLE;
    if (gamepad.buttonB.pressed)
        buttons |= PS_CIRCLE;
    if (gamepad.buttonA.pressed)
        buttons |= PS_CROSS;
    if (gamepad.buttonX.pressed)
        buttons |= PS_SQUARE;
    if (gamepad.buttonHome.pressed)
        buttons |= PS_HOME;
    return buttons;
}

// -1 to 1 as the controller reports it: 0 to 255 with the centre at 128
static uint8_t stick_byte(float value) {
    value = value < -1 ? -1 : value > 1 ? 1 : value;
    return (uint8_t)(128.5f + (value < 0 ? value * 128.0f : value * 127.0f));
}

static void add_touch(PlayStationState *state, GCControllerDirectionPad *finger, uint8_t number) {
    float x = finger.xAxis.value;
    float y = finger.yAxis.value;
    if (x == 0 && y == 0)
        return;   // GameController reports a lifted finger as the exact centre, and nothing else tells them apart
    PlayStationTouch *touch = &state->touches[state->touch_count++];
    touch->x = (uint16_t)((x + 1) / 2 * 1919 + 0.5f);
    touch->y = (uint16_t)((1 - y) / 2 * 1079 + 0.5f);
    touch->finger = number;
}

int gamepad_playstation_state(int slot, PlayStationState *state) {
    pthread_once(&start_once, start_watching);
    if (change_pending && rt_last_surface_hwnd)
        device_change();
    if (slot < 0 || slot >= PLAYSTATION_SLOTS)
        return 0;
    pthread_mutex_lock(&pads_mutex);
    GCController *controller = playstation_pads[slot].controller;
    *state = (PlayStationState){ .dualsense = playstation_pads[slot].dualsense,
                                 .connections = playstation_pads[slot].connections };
    pthread_mutex_unlock(&pads_mutex);
    GCExtendedGamepad *gamepad = controller.extendedGamepad;
    if (!gamepad)
        return 0;
    state->buttons = playstation_buttons(gamepad);
    state->sticks[0] = stick_byte(gamepad.leftThumbstick.xAxis.value);
    state->sticks[1] = stick_byte(-gamepad.leftThumbstick.yAxis.value);
    state->sticks[2] = stick_byte(gamepad.rightThumbstick.xAxis.value);
    state->sticks[3] = stick_byte(-gamepad.rightThumbstick.yAxis.value);
    state->triggers[0] = (uint8_t)(gamepad.leftTrigger.value * 255.0f + 0.5f);
    state->triggers[1] = (uint8_t)(gamepad.rightTrigger.value * 255.0f + 0.5f);
    if (state->triggers[0])
        state->buttons |= PS_L2;
    if (state->triggers[1])
        state->buttons |= PS_R2;
    // the touchpad has the same names on both controllers
    GCPhysicalInputProfile *profile = controller.physicalInputProfile;
    if (profile.buttons[GCInputDualShockTouchpadButton].pressed)
        state->buttons |= PS_TOUCHPAD;
    add_touch(state, profile.dpads[GCInputDualShockTouchpadOne], 0);
    add_touch(state, profile.dpads[GCInputDualShockTouchpadTwo], 1);
    return 1;
}

void gamepad_playstation_light(int slot, uint8_t red, uint8_t green, uint8_t blue) {
    if (slot < 0 || slot >= PLAYSTATION_SLOTS)
        return;
    pthread_mutex_lock(&pads_mutex);
    GCController *controller = playstation_pads[slot].controller;
    pthread_mutex_unlock(&pads_mutex);
    if (!controller)
        return;
    dispatch_async(output_queue, ^{
        controller.light.color = [[GCColor alloc] initWithRed:red / 255.0f green:green / 255.0f blue:blue / 255.0f];
    });
}
