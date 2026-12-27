// Checks displays of different densities (display.c with cocoa.c) on a made-up desk: each one is reported at its own
// size, a window is on the display it is on, borderless covers that display, and positions go there and back.
// From the framework root:
//   clang -arch arm64 -I. -Iwin64/runtime -Wl,-undefined,dynamic_lookup win64/tests/display_test.c
//     win64/runtime/cocoa.c -o /tmp/display_test && /tmp/display_test
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include "../runtime/display.c"
#include "game.h"
#include "host/window.h"

static int failures;
#define EXPECT(condition, text)                                                                                        \
    do {                                                                                                               \
        int passed = (condition);                                                                                      \
        printf("%s  %s\n", passed ? "ok  " : "FAIL", text);                                                            \
        failures += !passed;                                                                                           \
    } while (0)

// ---------------- the desk: a 2x laptop screen, a 1x TV on its left, a 1x monitor on its right ----------------

const RtGame rt_game = { .name = "test" };
void rt_log(const char *format, ...) {
    (void)format;
}
void win_relayout(void) {
}
uint64_t rt_window_monitor(uint64_t hwnd) {
    return hwnd;
}
int host_displays(HostDisplay *out, int max) {
    (void)max;
    HostDisplay desk[] = {
        { .id = 1, .current = { 3600, 2340, 1800, 1170, 120 }, .point_width = 1800 },
        { .id = 2, .current = { 1920, 1080, 1920, 1080, 60 }, .x = -1920, .point_width = 1920 },
        { .id = 3, .current = { 2560, 1440, 2560, 1440, 60 }, .x = 1800, .y = 100, .point_width = 2560 },
    };
    for (int i = 0; i < 3; i++) {
        out[i] = desk[i];
        out[i].modes = malloc(sizeof(HostDisplayMode));
        out[i].modes[0] = desk[i].current;
        out[i].mode_count = 1;
    }
    return 3;
}
void host_main_display_points(double *width, double *height) {
    *width = 1800;
    *height = 1170;
}
double host_main_display_pixels_per_point(void) {
    return 2;
}

// ---------------- the window: where cocoa.c puts it ----------------

static int covering;
static int placed[4];
static const HostWindowEvents *window_events;
static void *window_context;
void host_run_on_ui_thread(void (*work)(void *context), void *context) {
    work(context);
}
void host_app_start(const HostApp *app) {
    (void)app;
}
void host_cursor_keep(int keep) {
    (void)keep;
}
void gamepad_start(void) {
}
void host_windows_reset_layer_density(void) {
}
void host_window_describe(HostWindow *window, char *text, int size) {
    (void)window;
    snprintf(text, (size_t)size, "-");
}
static void place(int covers, int x, int y, int width, int height) {
    covering = covers;
    placed[0] = x;
    placed[1] = y;
    placed[2] = width;
    placed[3] = height;
}
HostWindow *host_window_new(int x, int y, int width, int height, HostWindowStyle style, const char *title,
                            const HostWindowEvents *events, void *context) {
    (void)style;
    (void)title;
    window_events = events;
    window_context = context;
    place(0, x, y, width, height);
    return (HostWindow *)1;
}
void host_window_place(HostWindow *window, int x, int y, int width, int height) {
    (void)window;
    place(0, x, y, width, height);
}
int host_window_place_covering(HostWindow *window, int x, int y, int width, int height) {
    (void)window;
    place(1, x, y, width, height);
    return 1;
}
void host_window_content(HostWindow *window, int *x, int *y, int *width, int *height) {
    (void)window;
    *x = placed[0];
    *y = placed[1];
    *width = placed[2];
    *height = placed[3];
}
static int sized_width;
void win_from_cocoa(uint64_t hwnd, uint32_t message, uint64_t wparam, uint64_t lparam) {
    (void)hwnd;
    (void)wparam;
    if (message == 5)   // WM_SIZE
        sized_width = (int)(lparam & 0xFFFF);
}

static int rect_is(int monitor, int left, int top, int right, int bottom) {
    int32_t rect[4];
    return rt_monitor_rect(rt_monitor_handle(monitor), rect) && rect[0] == left && rect[1] == top && rect[2] == right &&
           rect[3] == bottom;
}
static int placed_is(int covers, int x, int y, int width, int height) {
    return covering == covers && placed[0] == x && placed[1] == y && placed[2] == width && placed[3] == height;
}
// the point of a pixel, and that the point answers with the same pixel
static int maps(int x, int y, double point_x, double point_y) {
    HostSpot pixel = { 1, x, y };
    double scale;
    double left;
    double top;
    host_app_pixel_space(&pixel, &scale, &left, &top);
    HostSpot point = { 0, left + x * scale, top + y * scale };
    if (fabs(point.x - point_x) > 0.01 || fabs(point.y - point_y) > 0.01)
        return 0;
    host_app_pixel_space(&point, &scale, &left, &top);
    return lround((point.x - left) / scale) == x && lround((point.y - top) / scale) == y;
}

int main(void) {
    EXPECT(rect_is(0, 0, 0, 3600, 2340), "the main display is in its own pixels");
    EXPECT(rect_is(1, -1920, 0, 0, 1080), "the TV is 1920x1080, not the main display's density");
    EXPECT(rect_is(2, 3600, 100, 6160, 1540), "a display on the right starts after the main one's pixels");
    EXPECT(rt_monitor_of(100, 100, 1920, 1080) == rt_monitor_handle(0) &&
               rt_monitor_of(-1900, 50, 1280, 720) == rt_monitor_handle(1) &&
               rt_monitor_of(4000, 200, 1280, 720) == rt_monitor_handle(2) &&
               rt_monitor_of(-9000, 0, 100, 100) == rt_monitor_handle(1),
           "a window is on the display it is on, or the nearest");

    void *window = cocoa_window_new(1, -1900, 50, 1280, 720, 0, 0, 0, "test");
    EXPECT(maps(100, 200, 50, 100) && maps(-1000, 500, -1000, 500) && maps(3700, 300, 1900, 300),
           "pixels and points agree on each display");
    EXPECT(maps(3600, 200, 1800, 200) && maps(-1, 200, -1, 200) && maps(0, 200, 0, 100),
           "a pixel on the edge between two displays is on the one it starts");
    EXPECT(placed_is(0, -1900, 50, 1280, 720), "a small borderless window on the TV is a window");
    cocoa_window_set_client(window, -1920, 0, 1920, 1080);
    EXPECT(placed_is(1, -1920, 0, 1920, 1080), "one as large as the TV covers the TV");
    cocoa_window_set_client(window, 0, 0, 3600, 2340);
    EXPECT(placed_is(1, 0, 0, 3600, 2340), "one as large as the main display covers that one");

    place(1, -1920, 0, 1920, 1080);   // the player takes the covering window to the TV
    window_events->moved(window_context);
    EXPECT(placed_is(1, -1920, 0, 1920, 1080) && sized_width == 1920, "taken to the TV, it covers it at its size");

    displays[1].w = 1280;
    displays[1].h = 720;
    apply_mode(1, "test");
    EXPECT(maps(-1920, 0, -1920, 0) && maps(-1920 + 640, 360, -960, 540) && maps(100, 200, 50, 100),
           "a mode emulated on the TV fills the TV and leaves the main display alone");
    return failures != 0;
}
