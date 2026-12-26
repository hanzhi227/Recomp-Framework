// PlayStation controllers from GameController to the bytes a game reads through libScePad (runtime/gamepad.m and
// runtime/optional/scepad.c), with made up controllers: no hardware is touched, so nothing buzzes.
// macOS, from the framework root:
// clang -fobjc-arc -I. -Iwin64/runtime -Wl,-undefined,dynamic_lookup win64/tests/scepad_test.m \
//     -framework Foundation -framework GameController -framework CoreHaptics -o /tmp/scepad_test && /tmp/scepad_test
#include "../runtime/gamepad.m"
#include "../runtime/optional/scepad.c"
#include <assert.h>

uint64_t rt_last_surface_hwnd;
void win_from_cocoa(uint64_t hwnd, uint32_t message, uint64_t wparam, uint64_t lparam) {
}
void rt_log(const char *format, ...) {
}

// ---------------- made up controllers ----------------

@interface FakePlayer : NSObject
@property float level;
@property BOOL running;
@end
@implementation FakePlayer
- (BOOL)startAtTime:(NSTimeInterval)time error:(NSError **)error {
    self.running = YES;
    return YES;
}
- (BOOL)stopAtTime:(NSTimeInterval)time error:(NSError **)error {
    self.running = NO;
    return YES;
}
- (BOOL)sendParameters:(NSArray<CHHapticDynamicParameter *> *)parameters
                atTime:(NSTimeInterval)time
                 error:(NSError **)error {
    self.level = parameters[0].value;
    return YES;
}
@end

static int haptics_broken;
static int engines_made;
@interface FakeEngine : NSObject
@property BOOL playsHapticsOnly;
@property BOOL autoShutdownEnabled;
@property(copy) CHHapticEngineStoppedHandler stoppedHandler;
@property(copy) CHHapticEngineResetHandler resetHandler;
@property FakePlayer *player;
@end
@implementation FakeEngine
- (BOOL)startAndReturnError:(NSError **)error {
    return YES;
}
- (void)stopWithCompletionHandler:(CHHapticCompletionHandler)handler {
    self.player.running = NO;
}
- (id)createPlayerWithPattern:(CHHapticPattern *)pattern error:(NSError **)error {
    if (haptics_broken)
        return nil;
    self.player = [FakePlayer new];
    NSDictionary *parameter = [pattern exportDictionaryAndReturnError:nil][CHHapticPatternKeyPattern][1];
    self.player.level = [parameter[CHHapticPatternKeyParameter][CHHapticPatternKeyParameterValue] floatValue];
    return self.player;
}
@end

@interface FakeHaptics : NSObject
@property NSSet *supportedLocalities;
@property NSMutableDictionary<NSString *, FakeEngine *> *engines;
@end
@implementation FakeHaptics
- (id)createEngineWithLocality:(GCHapticsLocality)locality {
    engines_made++;
    self.engines[locality] = [FakeEngine new];
    return self.engines[locality];
}
@end

@interface FakeLight : NSObject
@property GCColor *color;
@end
@implementation FakeLight
@end

@interface FakeAxis : NSObject
@property float value;
@end
@implementation FakeAxis
@end

@interface FakeStick : NSObject
@property FakeAxis *xAxis;
@property FakeAxis *yAxis;
@end
@implementation FakeStick
- (instancetype)init {
    self = [super init];
    self.xAxis = [FakeAxis new];
    self.yAxis = [FakeAxis new];
    return self;
}
- (void)moveToX:(float)x y:(float)y {
    self.xAxis.value = x;
    self.yAxis.value = y;
}
@end

@interface FakeButton : NSObject
@property float value;
@property(getter=isPressed) BOOL pressed;
@end
@implementation FakeButton
@end

@interface FakeDpad : NSObject
@property FakeButton *up, *down, *left, *right;
@end
@implementation FakeDpad
@end

@interface FakeGamepad : NSObject
@property FakeDpad *dpad;
@property FakeStick *leftThumbstick, *rightThumbstick;
@property FakeButton *buttonA, *buttonB, *buttonX, *buttonY, *buttonMenu, *buttonOptions, *buttonHome;
@property FakeButton *leftShoulder, *rightShoulder, *leftTrigger, *rightTrigger;
@property FakeButton *leftThumbstickButton, *rightThumbstickButton;
@end
@implementation FakeGamepad
@end

@interface FakeProfile : NSObject
@property NSDictionary *buttons, *dpads;
@end
@implementation FakeProfile
@end

@interface FakeController : NSObject
@property NSString *productCategory, *vendorName;
@property FakeGamepad *extendedGamepad;
@property FakeProfile *physicalInputProfile;
@property FakeHaptics *haptics;
@property FakeLight *light;
@property NSInteger playerIndex;
@end
@implementation FakeController
- (instancetype)initWithCategory:(NSString *)category {
    self = [super init];
    self.productCategory = self.vendorName = category;
    FakeGamepad *gamepad = self.extendedGamepad = [FakeGamepad new];
    for (NSString *button in @[
             @"buttonA", @"buttonB", @"buttonX", @"buttonY", @"buttonMenu", @"buttonOptions", @"buttonHome",
             @"leftShoulder", @"rightShoulder", @"leftTrigger", @"rightTrigger", @"leftThumbstickButton",
             @"rightThumbstickButton"
         ])
        [gamepad setValue:[FakeButton new] forKey:button];
    gamepad.dpad = [FakeDpad new];
    for (NSString *direction in @[ @"up", @"down", @"left", @"right" ])
        [gamepad.dpad setValue:[FakeButton new] forKey:direction];
    gamepad.leftThumbstick = [FakeStick new];
    gamepad.rightThumbstick = [FakeStick new];
    self.physicalInputProfile = [FakeProfile new];
    self.physicalInputProfile.buttons = @{ GCInputDualShockTouchpadButton : [FakeButton new] };
    self.physicalInputProfile.dpads =
        @{ GCInputDualShockTouchpadOne : [FakeStick new], GCInputDualShockTouchpadTwo : [FakeStick new] };
    self.haptics = [FakeHaptics new];
    self.haptics.supportedLocalities =
        [NSSet setWithObjects:GCHapticsLocalityDefault, GCHapticsLocalityLeftHandle, GCHapticsLocalityRightHandle, nil];
    self.haptics.engines = [NSMutableDictionary new];
    self.light = [FakeLight new];
    return self;
}
@end

static void plug_in(FakeController *controller) {
    controller_connected((GCController *)controller);
}
static void unplug(FakeController *controller) {
    controller_disconnected((GCController *)controller);
}
static void finish_output(void) {
    dispatch_sync(output_queue, ^{
                  });
}

// ---------------- the game's calls ----------------

static uint32_t call(gfn function, uint64_t a, uint64_t b, uint64_t third) {
    CPU cpu = { .rcx = a, .rdx = b, .r8 = third };
    function(&cpu);
    return (uint32_t)cpu.rax;
}
static uint8_t sample[0x78];
static void read_sample(uint32_t handle) {
    memset(sample, 0xcc, sizeof sample);
    assert(call(I_libscepad_dll_scePadRead, handle, G(sample), 64) == 1);
}
static uint32_t buttons(void) {
    uint32_t bits;
    memcpy(&bits, sample, 4);
    return bits;
}
static uint32_t type_of(uint32_t handle) {
    uint32_t type = 99;
    assert(call(I_libscepad_dll_scePadGetControllerType, handle, G(&type), 0) == 0);
    return type;
}
static void vibrate(uint32_t handle, uint8_t large, uint8_t small) {
    uint8_t motor_levels[2] = { large, small };
    assert(call(I_libscepad_dll_scePadSetVibration, handle, G(motor_levels), 0) == 0);
    finish_output();
}
static int motor_level(FakeController *controller, GCHapticsLocality locality) {   // 0: still
    FakePlayer *player = controller.haptics.engines[locality].player;
    return player.running ? (int)(player.level * 255 + 0.5f) : 0;
}
static int light_is(FakeController *controller, int red, int green, int blue) {
    finish_output();
    GCColor *color = controller.light.color;
    return color && (int)(color.red * 255 + 0.5f) == red && (int)(color.green * 255 + 0.5f) == green &&
           (int)(color.blue * 255 + 0.5f) == blue;
}

// ---------------- tests ----------------

static uint32_t handles[4];

static void test_opening(void) {
    assert(call(I_libscepad_dll_scePadOpen, 1, 0, 0) == SCE_PAD_ERROR_NOT_INITIALIZED);
    assert(call(I_libscepad_dll_scePadInit, 0, 0, 0) == 0);
    for (int i = 0; i < 4; i++) {
        handles[i] = call(I_libscepad_dll_scePadOpen, i + 1, 0, 0);
        assert((int32_t)handles[i] > 0);
        assert(call(I_libscepad_dll_scePadSetVibrationMode, handles[i], 2, 0) == 0);
    }
    assert(call(I_libscepad_dll_scePadOpen, 1, 0, 0) == SCE_PAD_ERROR_ALREADY_OPENED);
    assert(call(I_libscepad_dll_scePadOpen, 5, 0, 0) == SCE_PAD_ERROR_INVALID_ARG);
    assert(call(I_libscepad_dll_scePadRead, 1, G(sample), 1) == SCE_PAD_ERROR_INVALID_HANDLE);
    assert(call(I_libscepad_dll_scePadRead, handles[0], G(sample), 65) == SCE_PAD_ERROR_INVALID_ARG);
}

static void test_no_controller(void) {
    uint8_t expected[0x78] = { 0 };
    memset(expected + 4, 0x80, 4);
    float one = 1;
    memcpy(expected + 0x18, &one, 4);
    memcpy(expected + 0x20, &one, 4);
    read_sample(handles[0]);
    assert(!memcmp(sample, expected, sizeof expected));
    assert(type_of(handles[0]) == CONTROLLER_NONE);
}

static void test_buttons(FakeController *controller) {
    FakeGamepad *gamepad = controller.extendedGamepad;
    struct {
        FakeButton *button;
        uint32_t bit;
    } expected[] = {
        { gamepad.buttonOptions, 0x1 },       { gamepad.leftThumbstickButton, 0x2 },
        { gamepad.rightThumbstickButton, 0x4 }, { gamepad.buttonMenu, 0x8 },
        { gamepad.dpad.up, 0x10 },            { gamepad.dpad.right, 0x20 },
        { gamepad.dpad.down, 0x40 },          { gamepad.dpad.left, 0x80 },
        { gamepad.leftShoulder, 0x400 },      { gamepad.rightShoulder, 0x800 },
        { gamepad.buttonY, 0x1000 },          { gamepad.buttonB, 0x2000 },
        { gamepad.buttonA, 0x4000 },          { gamepad.buttonX, 0x8000 },
        { gamepad.buttonHome, 0x10000 },
        { controller.physicalInputProfile.buttons[GCInputDualShockTouchpadButton], 0x100000 },
    };
    assert(call(I_libscepad_dll_scePadSetParticularMode, 1, 0, 0) == 0);
    for (int i = 0; i < (int)(sizeof expected / sizeof *expected); i++) {
        expected[i].button.pressed = YES;
        read_sample(handles[0]);
        assert(buttons() == expected[i].bit);
        expected[i].button.pressed = NO;
    }
    gamepad.buttonOptions.pressed = gamepad.buttonHome.pressed = gamepad.buttonA.pressed = YES;
    assert(call(I_libscepad_dll_scePadSetParticularMode, 0, 0, 0) == 0);
    read_sample(handles[0]);
    assert(buttons() == 0x4000);
    gamepad.buttonOptions.pressed = gamepad.buttonHome.pressed = gamepad.buttonA.pressed = NO;
    call(I_libscepad_dll_scePadSetParticularMode, 1, 0, 0);
}

static void test_sticks_and_triggers(FakeController *controller) {
    FakeGamepad *gamepad = controller.extendedGamepad;
    [gamepad.leftThumbstick moveToX:-1 y:1];   // up and left: both 0
    [gamepad.rightThumbstick moveToX:1 y:-1];
    read_sample(handles[0]);
    assert(sample[4] == 0 && sample[5] == 0 && sample[6] == 255 && sample[7] == 255);
    [gamepad.leftThumbstick moveToX:0.5f y:-0.5f];
    [gamepad.rightThumbstick moveToX:0 y:0];
    read_sample(handles[0]);
    assert(sample[4] == 192 && sample[5] == 192 && sample[6] == 0x80 && sample[7] == 0x80);
    [gamepad.leftThumbstick moveToX:0 y:0];

    gamepad.leftTrigger.value = 1;
    gamepad.rightTrigger.value = 0.5f;
    read_sample(handles[0]);
    assert(sample[8] == 255 && sample[9] == 128 && buttons() == 0x300);
    gamepad.leftTrigger.value = gamepad.rightTrigger.value = 0;
    read_sample(handles[0]);
    assert(sample[8] == 0 && sample[9] == 0 && buttons() == 0);
}

static void test_touchpad(FakeController *controller) {
    FakeStick *first = controller.physicalInputProfile.dpads[GCInputDualShockTouchpadOne];
    FakeStick *second = controller.physicalInputProfile.dpads[GCInputDualShockTouchpadTwo];
    uint16_t position[2];
    read_sample(handles[0]);
    assert(sample[0x34] == 0);
    [first moveToX:-1 y:1];   // the top left corner
    [second moveToX:1 y:-1];
    read_sample(handles[0]);
    assert(sample[0x34] == 2);
    memcpy(position, sample + 0x3c, 4);
    assert(position[0] == 0 && position[1] == 0 && sample[0x40] == 0);
    memcpy(position, sample + 0x44, 4);
    assert(position[0] == 1919 && position[1] == 1079 && sample[0x48] == 1);
    [first moveToX:0 y:0];   // the finger left behind is the first of one
    read_sample(handles[0]);
    memcpy(position, sample + 0x3c, 4);
    assert(sample[0x34] == 1 && position[0] == 1919 && sample[0x40] == 1);
    [second moveToX:0 y:0];
}

static void test_light(FakeController *controller) {
    uint8_t dark[3] = { 12, 12, 12 };
    uint8_t red[3] = { 200, 10, 5 };
    read_sample(handles[0]);
    assert(light_is(controller, 0, 0, 0x40));   // the first user's
    assert(call(I_libscepad_dll_scePadSetLightBar, handles[0], G(dark), 0) == SCE_PAD_ERROR_INVALID_COLOR);
    assert(call(I_libscepad_dll_scePadSetLightBar, handles[0], G(red), 0) == 0);
    assert(light_is(controller, 200, 10, 5));
    assert(call(I_libscepad_dll_scePadResetLightBar, handles[0], 0, 0) == 0);
    assert(light_is(controller, 0, 0, 0x40));
    call(I_libscepad_dll_scePadSetLightBar, handles[0], G(red), 0);
}

static void test_vibration(FakeController *controller) {
    vibrate(handles[0], 255, 51);
    assert(motor_level(controller, GCHapticsLocalityLeftHandle) == 255);
    assert(motor_level(controller, GCHapticsLocalityRightHandle) == 51);
    vibrate(handles[0], 100, 0);
    assert(motor_level(controller, GCHapticsLocalityLeftHandle) == 100);
    assert(motor_level(controller, GCHapticsLocalityRightHandle) == 0);

    playstation_app_active(0);
    finish_output();
    assert(motor_level(controller, GCHapticsLocalityLeftHandle) == 0);
    playstation_app_active(1);
    finish_output();
    assert(motor_level(controller, GCHapticsLocalityLeftHandle) == 100);

    // the system stopped the engine: the next level starts another
    FakeEngine *stopped = controller.haptics.engines[GCHapticsLocalityLeftHandle];
    stopped.stoppedHandler(CHHapticEngineStoppedReasonSystemError);
    finish_output();
    vibrate(handles[0], 90, 0);
    assert(controller.haptics.engines[GCHapticsLocalityLeftHandle] != stopped);
    assert(motor_level(controller, GCHapticsLocalityLeftHandle) == 90);

    // a game that stops asking
    usleep(2200000);
    finish_output();
    assert(motor_level(controller, GCHapticsLocalityLeftHandle) == 0);
    vibrate(handles[0], 90, 0);
    assert(motor_level(controller, GCHapticsLocalityLeftHandle) == 90);
}

static void test_one_motor(void) {
    FakeController *controller = [[FakeController alloc] initWithCategory:GCProductCategoryDualShock4];
    controller.haptics.supportedLocalities = [NSSet setWithObject:GCHapticsLocalityDefault];
    plug_in(controller);
    vibrate(handles[0], 20, 80);
    assert(motor_level(controller, GCHapticsLocalityDefault) == 80);
    unplug(controller);
    finish_output();
    assert(motor_level(controller, GCHapticsLocalityDefault) == 0);
}

static void test_broken_haptics(void) {
    FakeController *controller = [[FakeController alloc] initWithCategory:GCProductCategoryDualShock4];
    plug_in(controller);
    haptics_broken = 1;
    engines_made = 0;
    for (int level = 1; level < 60; level++)
        vibrate(handles[0], level, 0);
    assert(engines_made == 1);   // not one for each level
    haptics_broken = 0;
    usleep(1100000);
    vibrate(handles[0], 70, 0);
    assert(motor_level(controller, GCHapticsLocalityLeftHandle) == 70);
    unplug(controller);
    finish_output();
}

static void test_reconnecting(FakeController *controller) {
    uint8_t connections = sample[0x68];
    unplug(controller);
    finish_output();
    assert(motor_level(controller, GCHapticsLocalityLeftHandle) == 0);
    test_no_controller();
    vibrate(handles[0], 255, 255);   // nobody there: no error either
    FakeController *again = [[FakeController alloc] initWithCategory:GCProductCategoryDualShock4];
    plug_in(again);
    read_sample(handles[0]);
    assert(sample[0x4c] == 1 && sample[0x68] == connections + 1);
    assert(light_is(again, 200, 10, 5));   // the color the game set before
    assert(motor_level(again, GCHapticsLocalityLeftHandle) == 0);
    unplug(again);
}

static void test_two_controllers_and_xinput(void) {
    FakeController *dualshock = [[FakeController alloc] initWithCategory:GCProductCategoryDualShock4];
    FakeController *dualsense = [[FakeController alloc] initWithCategory:GCProductCategoryDualSense];
    FakeController *xbox = [[FakeController alloc] initWithCategory:@"Xbox One"];
    plug_in(dualshock);
    plug_in(dualsense);
    plug_in(dualsense);   // GameController may announce it twice
    plug_in(xbox);
    assert(type_of(handles[0]) == CONTROLLER_DUALSHOCK4 && type_of(handles[1]) == CONTROLLER_DUALSENSE);
    assert(type_of(handles[2]) == CONTROLLER_NONE);
    // each is seen on one side only
    assert(gamepad_connected(0) && !gamepad_connected(1));
    uint8_t state[16];
    xbox.extendedGamepad.buttonA.pressed = YES;
    assert(gamepad_state(0, state, 0) && state[5] == 0x10);
    read_sample(handles[0]);
    assert(buttons() == 0);
    dualsense.extendedGamepad.buttonA.pressed = YES;
    read_sample(handles[1]);
    assert(buttons() == 0x4000 && light_is(dualsense, 0, 0, 0));

    unplug(dualshock);   // the other one stays where it is, and the free slot is the next one's
    assert(type_of(handles[0]) == CONTROLLER_NONE && type_of(handles[1]) == CONTROLLER_DUALSENSE);
    plug_in(dualshock);
    assert(type_of(handles[0]) == CONTROLLER_DUALSHOCK4);

    unplug(xbox);
    assert(!gamepad_connected(0));
    playstation_apart = 0;   // games that don't ask for it: a PlayStation controller is an XInput controller
    unplug(dualsense);
    plug_in(dualsense);
    assert(gamepad_connected(0) && type_of(handles[1]) == CONTROLLER_NONE);
    playstation_apart = 1;
}

int main(void) {
    @autoreleasepool {
        pthread_once(&start_once, playstation_watch_app);   // instead of start_watching: no real controllers
        test_opening();
        test_no_controller();
        FakeController *controller = [[FakeController alloc] initWithCategory:GCProductCategoryDualShock4];
        plug_in(controller);
        read_sample(handles[0]);
        assert(sample[0x4c] == 1 && sample[0x68] == 1 && type_of(handles[0]) == CONTROLLER_DUALSHOCK4);
        test_light(controller);
        test_buttons(controller);
        test_sticks_and_triggers(controller);
        test_touchpad(controller);
        test_vibration(controller);
        test_reconnecting(controller);
        test_one_motor();
    test_broken_haptics();
        test_two_controllers_and_xinput();
    }
    return 0;
}
