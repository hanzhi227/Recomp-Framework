// The win64 runtime's Direct3D 11 bridge (win64/runtime/optional/d3d11_dxmt.c) without a game: this program makes
// the calls a recompiled game would, the way the translated code makes them (arguments in a CPU's registers and
// on a guest stack, a method called by the address in the object's vtable), and checks what comes back.
//
// What it doesn't cover: a window on the screen (the swap chain here presents to a Metal layer that no window
// shows), drawing with shaders (see d3d11_test.cpp), and the many methods it doesn't call, whose shims come from
// the same generator as the ones it does.
#include <CoreGraphics/CGGeometry.h>
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
// the Windows headers first, as in the bridge: for the structures, and each method's place in its vtable
#define CINTERFACE
#define COBJMACROS
#include <d3d11_4.h>
#include <dxgi1_6.h>
#undef interface
#include "game.h"
#include "rt.h"

// ---------------- the runtime's side, as far as the bridge needs it ----------------

void rt_log(const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    vfprintf(stderr, format, arguments);
    va_end(arguments);
}

// where a game's NGX library keeps the functions it calls
#define NGX_FUNCTIONS 13
static uint64_t ngx_table[NGX_FUNCTIONS];

const RtGame rt_game = { .exe = "Test.exe", .win_dir = "C:\\Games\\Test",
                         .dxmt_options = "d3d11.maxTessFactor=8", .ngx_functions = (uint64_t)ngx_table };

// An address the game can call. Here call_export calls it, which takes the function itself.
uint64_t rt_host_fn(gfn function, const char *name) {
    (void)name;
    return (uint64_t)(uintptr_t)function;
}

int (*rt_unknown_call)(CPU *c, uint64_t target);
uint64_t rt_last_surface_hwnd;
int rt_take_screenshot_request(char path[1024]) {
    (void)path;
    return 0;
}

// The Objective-C runtime, declared here: its own headers define BOOL differently from the Windows headers.
void objc_msgSend(void);
void *sel_registerName(const char *name);
void *objc_getClass(const char *name);

// The runtime's window system gives the bridge a window's Metal layer. Here there is one window, with this
// handle, and its layer is in no window at all.
#define THE_WINDOW 0x10042ull
static void *the_layer;

void *rt_window_metal_layer(uint64_t hwnd) {
    return hwnd == THE_WINDOW ? the_layer : NULL;
}

// It also tells the bridge the window's size and the monitors (window.c, display.c). Here: a window that draws
// 800x450 pixels, and one monitor with three modes, the last of them its current one.
#define THE_MONITOR 0x4D4F4E0000000001ull
#define WINDOW_WIDTH 800
#define WINDOW_HEIGHT 450

typedef struct {
    uint32_t width, height, hertz;
} TestMode;
static const TestMode the_modes[] = { { 1280, 720, 60 }, { 1920, 1080, 60 }, { 2560, 1440, 120 } };
#define MODE_COUNT 3

int rt_window_client_size(uint64_t hwnd, int *width, int *height) {
    if (hwnd != THE_WINDOW)
        return 0;
    *width = WINDOW_WIDTH;
    *height = WINDOW_HEIGHT;
    return 1;
}

uint64_t rt_window_monitor(uint64_t hwnd) {
    return hwnd == THE_WINDOW ? THE_MONITOR : 0;
}

uint64_t rt_monitor_handle(int index) {
    return index == 0 ? THE_MONITOR : 0;
}

int rt_monitor_index(uint64_t monitor) {
    return monitor == THE_MONITOR ? 0 : -1;
}

int rt_monitor_rect(uint64_t monitor, int32_t rect[4]) {
    if (monitor != THE_MONITOR)
        return 0;
    rect[0] = 0;
    rect[1] = 0;
    rect[2] = (int32_t)the_modes[MODE_COUNT - 1].width;
    rect[3] = (int32_t)the_modes[MODE_COUNT - 1].height;
    return 1;
}

int rt_monitor_mode(uint64_t monitor, int number, uint32_t *width, uint32_t *height, uint32_t *hertz) {
    if (monitor != THE_MONITOR || number < -1 || number >= MODE_COUNT)
        return 0;
    const TestMode *mode = &the_modes[number == -1 ? MODE_COUNT - 1 : number];
    *width = mode->width;
    *height = mode->height;
    *hertz = mode->hertz;
    return 1;
}

void I_d3d11_dll_D3D11CreateDevice(CPU *c);
void I_dxgi_dll_CreateDXGIFactory1(CPU *c);

// ---------------- calling like the game ----------------

#define MOST_ARGUMENTS 12
#define RETURN_ADDRESS 0x1400abcdefull   // what a call pushes; nothing returns to it here

static uint64_t guest_stack[8192];
static CPU cpu;
static int problems;

// Puts the arguments where a Win64 call has them: the first four in registers, the rest on the stack above the
// return address and the 32 bytes every caller leaves free.
static void place_arguments(int count, va_list arguments) {
    cpu.rsp = (uint64_t)(uintptr_t)&guest_stack[8192 - 2 * MOST_ARGUMENTS];
    uint64_t *stack = (uint64_t *)(uintptr_t)cpu.rsp;
    for (int position = 0; position < count; position++) {
        uint64_t value = va_arg(arguments, uint64_t);
        if (position == 0)
            cpu.rcx = value;
        else if (position == 1)
            cpu.rdx = value;
        else if (position == 2)
            cpu.r8 = value;
        else if (position == 3)
            cpu.r9 = value;
        else
            stack[position] = value;
    }
    cpu.rsp -= 8;
    *(uint64_t *)(uintptr_t)cpu.rsp = RETURN_ADDRESS;
}

// A call of one of the DLLs' exports. The translated code pops the return address itself afterwards.
static uint64_t call_export(void (*export)(CPU *c), int count, ...) {
    va_list arguments;
    va_start(arguments, count);
    place_arguments(count, arguments);
    va_end(arguments);
    export(&cpu);
    return cpu.rax;
}

// A call of the method at `offset` in the object's vtable: an address that is no guest function, which the
// translated code hands to call_ind_slow, and that to rt_unknown_call.
static uint64_t call_method(void *object, size_t offset, int count, ...) {
    va_list arguments;
    va_start(arguments, count);
    place_arguments(count, arguments);
    va_end(arguments);
    uint64_t stack_before = cpu.rsp;
    uint64_t target = *(uint64_t *)(*(char **)object + offset);
    if (!rt_unknown_call || !rt_unknown_call(&cpu, target)) {
        printf("FAILED the bridge doesn't know the function at vtable offset %zu\n", offset);
        problems++;
        return 0;
    }
    if (cpu.rsp != stack_before + 8) {
        printf("FAILED the call at vtable offset %zu left the stack pointer wrong\n", offset);
        problems++;
    }
    return cpu.rax;
}

#define P(pointer) ((uint64_t)(uintptr_t)(pointer))
#define METHOD(type, name) offsetof(type##Vtbl, name)

static void check(const char *what, int right) {
    printf("%s %s\n", right ? "ok    " : "FAILED", what);
    if (!right)
        problems++;
}

// ---------------- the tests ----------------

static ID3D11Device *device;
static ID3D11DeviceContext *context;

static void test_device(void) {
    D3D_FEATURE_LEVEL level = 0;
    uint64_t result =
        call_export(I_d3d11_dll_D3D11CreateDevice, 10, P(NULL), (uint64_t)D3D_DRIVER_TYPE_HARDWARE, P(NULL),
                    (uint64_t)0, P(NULL), (uint64_t)0, (uint64_t)D3D11_SDK_VERSION, P(&device), P(&level), P(&context));
    check("D3D11CreateDevice (ten arguments, six of them on the stack)", (uint32_t)result == 0 && device && context);
    if (!device)
        return;
    check("its feature level, written through a pointer", level >= D3D_FEATURE_LEVEL_11_0);

    uint64_t returned_level = call_method(device, METHOD(ID3D11Device, GetFeatureLevel), 1, P(device));
    check("ID3D11Device::GetFeatureLevel (a value returned)", (D3D_FEATURE_LEVEL)returned_level == level);

    uint64_t count = call_method(device, METHOD(ID3D11Device, AddRef), 1, P(device));
    uint64_t count_after = call_method(device, METHOD(ID3D11Device, Release), 1, P(device));
    check("AddRef and Release", count_after == count - 1);

    // an interface asked for by its ID, and a method only that interface has
    ID3D11Device1 *device1 = NULL;
    result =
        call_method(device, METHOD(ID3D11Device, QueryInterface), 3, P(device), P(&IID_ID3D11Device1), P(&device1));
    check("QueryInterface for ID3D11Device1", (uint32_t)result == 0 && device1);
    if (device1) {
        ID3D11DeviceContext1 *context1 = NULL;
        call_method(device1, METHOD(ID3D11Device1, GetImmediateContext1), 2, P(device1), P(&context1));
        check("ID3D11Device1::GetImmediateContext1 (an object handed back by a method that returns nothing)",
              context1 != NULL);
        if (context1) {
            uint64_t type = call_method(context1, METHOD(ID3D11DeviceContext1, GetType), 1, P(context1));
            check("a method of the object it handed back", type == D3D11_DEVICE_CONTEXT_IMMEDIATE);
            call_method(context1, METHOD(ID3D11DeviceContext1, Release), 1, P(context1));
        }
        call_method(device1, METHOD(ID3D11Device1, Release), 1, P(device1));
    }

    // an interface DXMT doesn't have: the failure must come back as one
    GUID nothing = { 0x12345678, 0x1234, 0x1234, { 1, 2, 3, 4, 5, 6, 7, 8 } };
    void *unknown = (void *)1;
    result = call_method(device, METHOD(ID3D11Device, QueryInterface), 3, P(device), P(&nothing), P(&unknown));
    check("QueryInterface for an interface that doesn't exist fails", (int32_t)result < 0);
}

static ID3D11Texture2D *make_sized_texture(int width, int height, DXGI_FORMAT format, D3D11_USAGE usage, UINT bind,
                                           UINT cpu_access) {
    D3D11_TEXTURE2D_DESC description = { 0 };
    description.Width = (UINT)width;
    description.Height = (UINT)height;
    description.MipLevels = 1;
    description.ArraySize = 1;
    description.Format = format;
    description.SampleDesc.Count = 1;
    description.Usage = usage;
    description.BindFlags = bind;
    description.CPUAccessFlags = cpu_access;
    ID3D11Texture2D *texture = NULL;
    uint64_t result =
        call_method(device, METHOD(ID3D11Device, CreateTexture2D), 4, P(device), P(&description), P(NULL), P(&texture));
    if ((uint32_t)result != 0)
        return NULL;
    return texture;
}

static ID3D11Texture2D *make_texture(DXGI_FORMAT format, D3D11_USAGE usage, UINT bind, UINT cpu_access) {
    return make_sized_texture(64, 64, format, usage, bind, cpu_access);
}

static void test_clear_and_read_back(void) {
    ID3D11Texture2D *target =
        make_texture(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0);
    ID3D11Texture2D *staging = make_texture(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ);
    check("ID3D11Device::CreateTexture2D", target && staging);
    if (!target || !staging)
        return;

    D3D11_TEXTURE2D_DESC description = { 0 };
    call_method(target, METHOD(ID3D11Texture2D, GetDesc), 2, P(target), P(&description));
    check("ID3D11Texture2D::GetDesc (a structure filled in)",
          description.Width == 64 && description.Format == DXGI_FORMAT_R8G8B8A8_UNORM);

    ID3D11RenderTargetView *view = NULL;
    uint64_t result =
        call_method(device, METHOD(ID3D11Device, CreateRenderTargetView), 4, P(device), P(target), P(NULL), P(&view));
    check("ID3D11Device::CreateRenderTargetView", (uint32_t)result == 0 && view);
    if (!view)
        return;

    const float orange[4] = { 1.0f, 0.5f, 0.0f, 1.0f };
    call_method(context, METHOD(ID3D11DeviceContext, ClearRenderTargetView), 3, P(context), P(view), P(orange));
    call_method(context, METHOD(ID3D11DeviceContext, CopyResource), 3, P(context), P(staging), P(target));

    D3D11_MAPPED_SUBRESOURCE mapped = { 0 };
    result = call_method(context, METHOD(ID3D11DeviceContext, Map), 6, P(context), P(staging), (uint64_t)0,
                         (uint64_t)D3D11_MAP_READ, (uint64_t)0, P(&mapped));
    check("ID3D11DeviceContext::Map (six arguments, two of them on the stack)", (uint32_t)result == 0 && mapped.pData);
    if (mapped.pData) {
        const unsigned char *pixel = (const unsigned char *)mapped.pData + 32 * mapped.RowPitch + 32 * 4;
        // a colour of 0.5 may round to 127 or 128
        check("the cleared colour, read back",
              pixel[0] == 255 && (pixel[1] == 127 || pixel[1] == 128) && pixel[2] == 0 && pixel[3] == 255);
        call_method(context, METHOD(ID3D11DeviceContext, Unmap), 3, P(context), P(staging), (uint64_t)0);
    }

    // the object a getter hands back: the view's texture
    ID3D11Resource *resource = NULL;
    call_method(view, METHOD(ID3D11RenderTargetView, GetResource), 2, P(view), P(&resource));
    check("ID3D11RenderTargetView::GetResource", resource == (ID3D11Resource *)target);
    if (resource)
        call_method(resource, METHOD(ID3D11Resource, Release), 1, P(resource));

    call_method(view, METHOD(ID3D11RenderTargetView, Release), 1, P(view));
    call_method(staging, METHOD(ID3D11Texture2D, Release), 1, P(staging));
    call_method(target, METHOD(ID3D11Texture2D, Release), 1, P(target));
}

// ClearDepthStencilView(view, flags, FLOAT depth, UINT8 stencil): the depth is the call's fourth argument, which
// Win64 passes in xmm3 and not in r9.
static void test_float_argument(void) {
    ID3D11Texture2D *depth = make_texture(DXGI_FORMAT_D32_FLOAT, D3D11_USAGE_DEFAULT, D3D11_BIND_DEPTH_STENCIL, 0);
    ID3D11Texture2D *staging = make_texture(DXGI_FORMAT_D32_FLOAT, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ);
    check("depth textures", depth && staging);
    if (!depth || !staging)
        return;
    ID3D11DepthStencilView *view = NULL;
    uint64_t result =
        call_method(device, METHOD(ID3D11Device, CreateDepthStencilView), 4, P(device), P(depth), P(NULL), P(&view));
    check("ID3D11Device::CreateDepthStencilView", (uint32_t)result == 0 && view);
    if (!view)
        return;

    cpu.xmm[3].f[0] = 0.25f;
    call_method(context, METHOD(ID3D11DeviceContext, ClearDepthStencilView), 5, P(context), P(view),
                (uint64_t)D3D11_CLEAR_DEPTH, (uint64_t)0xdeadbeef /* r9: not where a float is */, (uint64_t)0);
    call_method(context, METHOD(ID3D11DeviceContext, CopyResource), 3, P(context), P(staging), P(depth));

    D3D11_MAPPED_SUBRESOURCE mapped = { 0 };
    result = call_method(context, METHOD(ID3D11DeviceContext, Map), 6, P(context), P(staging), (uint64_t)0,
                         (uint64_t)D3D11_MAP_READ, (uint64_t)0, P(&mapped));
    check("mapping the depth copy", (uint32_t)result == 0 && mapped.pData);
    if (mapped.pData) {
        float cleared_to;
        memcpy(&cleared_to, (const char *)mapped.pData + 32 * mapped.RowPitch + 32 * 4, sizeof cleared_to);
        printf("       depth read back: %g\n", cleared_to);
        check("ClearDepthStencilView's depth, a float argument in xmm3", cleared_to == 0.25f);
        call_method(context, METHOD(ID3D11DeviceContext, Unmap), 3, P(context), P(staging), (uint64_t)0);
    }
    call_method(view, METHOD(ID3D11DepthStencilView, Release), 1, P(view));
    call_method(staging, METHOD(ID3D11Texture2D, Release), 1, P(staging));
    call_method(depth, METHOD(ID3D11Texture2D, Release), 1, P(depth));
}

static void test_swap_chain(void) {
    the_layer = ((void *(*)(void *, void *))objc_msgSend)(objc_getClass("CAMetalLayer"), sel_registerName("layer"));
    check("a Metal layer to present to", the_layer != NULL);

    IDXGIFactory1 *factory = NULL;
    call_export(I_dxgi_dll_CreateDXGIFactory1, 2, P(&IID_IDXGIFactory1), P(&factory));
    if (!factory || !the_layer)
        return;

    DXGI_SWAP_CHAIN_DESC description = { 0 };
    description.BufferDesc.Width = 640;
    description.BufferDesc.Height = 480;
    description.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    description.SampleDesc.Count = 1;
    description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    description.BufferCount = 2;
    description.OutputWindow = (HWND)(uintptr_t)THE_WINDOW;
    description.Windowed = TRUE;
    description.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    IDXGISwapChain *swap_chain = NULL;
    uint64_t result = call_method(factory, METHOD(IDXGIFactory1, CreateSwapChain), 4, P(factory), P(device),
                                  P(&description), P(&swap_chain));
    check("IDXGIFactory::CreateSwapChain for the window", (uint32_t)result == 0 && swap_chain);
    if (swap_chain) {
        void *layer_device = ((void *(*)(void *, void *))objc_msgSend)(the_layer, sel_registerName("device"));
        check("the window's layer got the device DXMT renders on", layer_device != NULL);

        ID3D11Texture2D *back_buffer = NULL;
        result = call_method(swap_chain, METHOD(IDXGISwapChain, GetBuffer), 4, P(swap_chain), (uint64_t)0,
                             P(&IID_ID3D11Texture2D), P(&back_buffer));
        check("IDXGISwapChain::GetBuffer", (uint32_t)result == 0 && back_buffer);
        if (back_buffer) {
            D3D11_TEXTURE2D_DESC buffer_description = { 0 };
            call_method(back_buffer, METHOD(ID3D11Texture2D, GetDesc), 2, P(back_buffer), P(&buffer_description));
            check("the back buffer has the swap chain's size",
                  buffer_description.Width == 640 && buffer_description.Height == 480);
            ID3D11RenderTargetView *view = NULL;
            call_method(device, METHOD(ID3D11Device, CreateRenderTargetView), 4, P(device), P(back_buffer), P(NULL),
                        P(&view));
            const float blue[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
            int presented = 0;
            for (int frame = 0; view && frame < 3; frame++) {
                call_method(context, METHOD(ID3D11DeviceContext, ClearRenderTargetView), 3, P(context), P(view),
                            P(blue));
                result = call_method(swap_chain, METHOD(IDXGISwapChain, Present), 3, P(swap_chain), (uint64_t)0,
                                     (uint64_t)0);
                presented += (uint32_t)result == 0;
            }
            check("three frames cleared and presented", presented == 3);
            CGSize size = ((CGSize (*)(void *, void *))objc_msgSend)(the_layer, sel_registerName("drawableSize"));
            printf("       the layer's drawable size: %gx%g\n", size.width, size.height);
            check("the layer draws at the swap chain's size", size.width == 640 && size.height == 480);
            if (view)
                call_method(view, METHOD(ID3D11RenderTargetView, Release), 1, P(view));
            call_method(back_buffer, METHOD(ID3D11Texture2D, Release), 1, P(back_buffer));
        }
        call_method(swap_chain, METHOD(IDXGISwapChain, Release), 1, P(swap_chain));
    }

    // a swap chain made without a size takes the window's
    description.BufferDesc.Width = 0;
    description.BufferDesc.Height = 0;
    swap_chain = NULL;
    result = call_method(factory, METHOD(IDXGIFactory1, CreateSwapChain), 4, P(factory), P(device), P(&description),
                         P(&swap_chain));
    check("a swap chain with no size of its own", (uint32_t)result == 0 && swap_chain);
    if (swap_chain) {
        DXGI_SWAP_CHAIN_DESC made = { 0 };
        call_method(swap_chain, METHOD(IDXGISwapChain, GetDesc), 2, P(swap_chain), P(&made));
        printf("       its size: %ux%u\n", made.BufferDesc.Width, made.BufferDesc.Height);
        check("has the window's size",
              made.BufferDesc.Width == WINDOW_WIDTH && made.BufferDesc.Height == WINDOW_HEIGHT);
        call_method(swap_chain, METHOD(IDXGISwapChain, Release), 1, P(swap_chain));
    }
    call_method(factory, METHOD(IDXGIFactory1, Release), 1, P(factory));
}

// The guest's DXGI_OUTPUT_DESC: its name in 16-bit characters.
typedef struct {
    uint16_t DeviceName[32];
    RECT DesktopCoordinates;
    BOOL AttachedToDesktop;
    DXGI_MODE_ROTATION Rotation;
    HMONITOR Monitor;
} GuestOutputDescription;

static void test_output(IDXGIAdapter1 *adapter) {
    IDXGIOutput *output = NULL;
    uint64_t result = call_method(adapter, METHOD(IDXGIAdapter1, EnumOutputs), 3, P(adapter), (uint64_t)0, P(&output));
    check("IDXGIAdapter::EnumOutputs: the monitor", (uint32_t)result == 0 && output);
    IDXGIOutput *second = NULL;
    result = call_method(adapter, METHOD(IDXGIAdapter1, EnumOutputs), 3, P(adapter), (uint64_t)1, P(&second));
    check("and no second one", (uint32_t)result == (uint32_t)DXGI_ERROR_NOT_FOUND);
    if (!output)
        return;

    GuestOutputDescription description;
    memset(&description, 0xAA, sizeof description);
    result = call_method(output, METHOD(IDXGIOutput, GetDesc), 2, P(output), P(&description));
    char name[33] = "";
    for (int k = 0; k < 32 && description.DeviceName[k] && description.DeviceName[k] != 0xAAAA; k++)
        name[k] = (char)description.DeviceName[k];
    printf("       output: \"%s\", %dx%d\n", name, (int)description.DesktopCoordinates.right,
           (int)description.DesktopCoordinates.bottom);
    check("IDXGIOutput::GetDesc: its name, place and monitor handle",
          (uint32_t)result == 0 && !strcmp(name, "\\\\.\\DISPLAY1") && description.DesktopCoordinates.right == 2560 &&
              description.DesktopCoordinates.bottom == 1440 && (uint64_t)(uintptr_t)description.Monitor == THE_MONITOR);

    UINT count = 0;
    result = call_method(output, METHOD(IDXGIOutput, GetDisplayModeList), 5, P(output),
                         (uint64_t)DXGI_FORMAT_R8G8B8A8_UNORM, (uint64_t)0, P(&count), P(NULL));
    check("IDXGIOutput::GetDisplayModeList counts the modes", (uint32_t)result == 0 && count == MODE_COUNT);
    if (count == MODE_COUNT) {
        DXGI_MODE_DESC modes[MODE_COUNT];
        memset(modes, 0, sizeof modes);
        result = call_method(output, METHOD(IDXGIOutput, GetDisplayModeList), 5, P(output),
                             (uint64_t)DXGI_FORMAT_R8G8B8A8_UNORM, (uint64_t)0, P(&count), P(modes));
        int found = 0;
        for (UINT k = 0; k < count; k++) {
            printf("       mode: %ux%u at %u/%u Hz\n", modes[k].Width, modes[k].Height, modes[k].RefreshRate.Numerator,
                   modes[k].RefreshRate.Denominator);
            found += modes[k].Width == 2560 && modes[k].Height == 1440 && modes[k].RefreshRate.Numerator == 120;
        }
        check("and lists them", (uint32_t)result == 0 && found == 1);
    }
    call_method(output, METHOD(IDXGIOutput, Release), 1, P(output));
}

// The guest's DXGI_ADAPTER_DESC1: its name in 16-bit characters, where the host's structure has 32-bit ones.
typedef struct {
    uint16_t Description[128];
    UINT VendorId;
    UINT DeviceId;
    UINT SubSysId;
    UINT Revision;
    SIZE_T DedicatedVideoMemory;
    SIZE_T DedicatedSystemMemory;
    SIZE_T SharedSystemMemory;
    LUID AdapterLuid;
    UINT Flags;
} GuestAdapterDescription1;

static void test_gpu_preference(IDXGIFactory1 *factory) {
    IDXGIFactory6 *factory6 = NULL;
    uint64_t result = call_method(factory, METHOD(IDXGIFactory1, QueryInterface), 3, P(factory),
                                  P(&IID_IDXGIFactory6), P(&factory6));
    check("QueryInterface for IDXGIFactory6", (uint32_t)result == 0 && factory6);
    if (!factory6)
        return;

    // The IID is in the last argument register and the adapter pointer is on the guest stack.
    IDXGIAdapter1 *adapter = NULL;
    result = call_method(factory6, METHOD(IDXGIFactory6, EnumAdapterByGpuPreference), 5, P(factory6),
                         (uint64_t)0, (uint64_t)DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, P(&IID_IDXGIAdapter1),
                         P(&adapter));
    check("EnumAdapterByGpuPreference", (uint32_t)result == 0 && adapter);
    if (adapter) {
        GuestAdapterDescription1 description = {0};
        result = call_method(adapter, METHOD(IDXGIAdapter1, GetDesc1), 2, P(adapter), P(&description));
        check("the preferred adapter is usable hardware",
              (uint32_t)result == 0 && description.VendorId && !(description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE));
        call_method(adapter, METHOD(IDXGIAdapter1, Release), 1, P(adapter));
    }
    call_method(factory6, METHOD(IDXGIFactory6, Release), 1, P(factory6));
}

static void test_dxgi(void) {
    IDXGIFactory1 *factory = NULL;
    uint64_t result = call_export(I_dxgi_dll_CreateDXGIFactory1, 2, P(&IID_IDXGIFactory1), P(&factory));
    check("CreateDXGIFactory1", (uint32_t)result == 0 && factory);
    if (!factory)
        return;
    test_gpu_preference(factory);
    IDXGIAdapter1 *adapter = NULL;
    result = call_method(factory, METHOD(IDXGIFactory1, EnumAdapters1), 3, P(factory), (uint64_t)0, P(&adapter));
    check("IDXGIFactory1::EnumAdapters1", (uint32_t)result == 0 && adapter);
    if (adapter) {
        // filled with a pattern, to see what the call wrote and that it wrote nothing past the guest's structure
        struct {
            GuestAdapterDescription1 description;
            uint64_t after;
        } guest;
        memset(&guest, 0xAA, sizeof guest);
        result = call_method(adapter, METHOD(IDXGIAdapter1, GetDesc1), 2, P(adapter), P(&guest.description));
        char name[129] = "";
        for (int k = 0; k < 128 && guest.description.Description[k]; k++)
            name[k] = guest.description.Description[k] < 128 ? (char)guest.description.Description[k] : '?';
        printf("       adapter: \"%s\", vendor 0x%04x, %llu MB\n", name, guest.description.VendorId,
               (unsigned long long)(guest.description.DedicatedVideoMemory >> 20));
        // every Mac this runs on has an Apple GPU; the name is checked to see that no character was dropped
        check("IDXGIAdapter1::GetDesc1 (a name in 16-bit characters)",
              (uint32_t)result == 0 && !strncmp(name, "Apple", 5) && guest.description.VendorId == 0x106b &&
                  guest.description.Flags != 0xAAAAAAAA);
        check("and nothing written after the guest's structure", guest.after == 0xAAAAAAAAAAAAAAAAull);
        test_output((IDXGIAdapter1 *)adapter);
        call_method(adapter, METHOD(IDXGIAdapter1, Release), 1, P(adapter));
    }
    call_method(factory, METHOD(IDXGIFactory1, Release), 1, P(factory));
}

// ---------------- DLSS super resolution on MetalFX (win64/runtime/optional/ngx_dxmt.c) ----------------
// A game's NGX library calls the functions in its table. This draws what a game would: a picture at a lower
// resolution that moves and whose samples shift a little each frame (jitter), with motion vectors, and compares
// the upscaled picture with the same picture drawn at the full resolution.

// The table's order, and the methods' places in the parameters object's vtable.
enum { NGX_INIT_EXT = 1, NGX_SHUTDOWN = 3, NGX_CREATE_FEATURE = 7, NGX_EVALUATE_FEATURE, NGX_RELEASE_FEATURE,
       NGX_ALLOCATE_PARAMETERS, NGX_GET_CAPABILITY_PARAMETERS, NGX_DESTROY_PARAMETERS };
enum { SET_POINTER = 0, SET_RESOURCE = 2, SET_INT, SET_UINT, SET_DOUBLE, SET_FLOAT, SET_ULL,
       GET_POINTER, GET_RESOURCE = 10, GET_INT, GET_UINT, GET_DOUBLE, GET_FLOAT, GET_ULL };
#define SLOT(method) ((size_t)(method) * 8)
#define NGX_SUCCESS 1u
#define NGX_NOT_SUPPORTED 0xBAD00001u
#define NGX_SUPER_SAMPLING 1u
// HDR colour, motion vectors in render resolution, reversed depth, automatic exposure
#define DLSS_CREATE_FLAGS (1 | 2 | 8 | 0x40)

#define NGX_CALL(function, ...) ((uint32_t)call_export((gfn)PTR(ngx_table[function]), __VA_ARGS__))

static void set_int(void *parameters, const char *name, int value) {
    call_method(parameters, SLOT(SET_INT), 3, P(parameters), P(name), (uint64_t)(uint32_t)value);
}

static void set_float(void *parameters, const char *name, float value) {
    cpu.xmm[2].f[0] = value;
    call_method(parameters, SLOT(SET_FLOAT), 3, P(parameters), P(name), (uint64_t)0xdeadbeef /* not where it is */);
}

static void set_resource(void *parameters, const char *name, ID3D11Texture2D *texture) {
    call_method(parameters, SLOT(SET_RESOURCE), 3, P(parameters), P(name), P(texture));
}

static unsigned get_uint(void *parameters, const char *name) {
    unsigned value = 0xAAAAAAAA;
    call_method(parameters, SLOT(GET_UINT), 3, P(parameters), P(name), P(&value));
    return value;
}

static void test_ngx_parameters(void *parameters) {
    int available = 0;
    int needs_driver = -1;
    call_method(parameters, SLOT(GET_INT), 3, P(parameters), P("SuperSampling.Available"), P(&available));
    call_method(parameters, SLOT(GET_INT), 3, P(parameters), P("SuperSampling.NeedsUpdatedDriver"), P(&needs_driver));
    check("NGX says DLSS is available, with no driver update", available == 1 && needs_driver == 0);

    float a_float = 0;
    double a_double = 0;
    uint64_t an_integer = 0;
    ID3D11Texture2D *a_resource = NULL;
    set_float(parameters, "Test.Float", 1.25f);
    call_method(parameters, SLOT(GET_FLOAT), 3, P(parameters), P("Test.Float"), P(&a_float));
    cpu.xmm[2].d[0] = -2.5;
    call_method(parameters, SLOT(SET_DOUBLE), 3, P(parameters), P("Test.Double"), (uint64_t)0);
    call_method(parameters, SLOT(GET_DOUBLE), 3, P(parameters), P("Test.Double"), P(&a_double));
    call_method(parameters, SLOT(SET_ULL), 3, P(parameters), P("Test.Integer"), (uint64_t)0x123456789ABCull);
    call_method(parameters, SLOT(GET_ULL), 3, P(parameters), P("Test.Integer"), P(&an_integer));
    set_resource(parameters, "Test.Resource", (ID3D11Texture2D *)&a_float);
    call_method(parameters, SLOT(GET_RESOURCE), 3, P(parameters), P("Test.Resource"), P(&a_resource));
    check("NGX parameters of each type come back as they were set",
          a_float == 1.25f && a_double == -2.5 && an_integer == 0x123456789ABCull &&
              a_resource == (ID3D11Texture2D *)&a_float);
}

static void test_dlss_sizes(void *parameters) {
    // the value of PerfQualityValue and the size to render at for a 3024x1890 picture
    static const struct {
        const char *name;
        int quality;
        unsigned width, height;
    } modes[] = {
        { "ultra performance", 3, 1008, 630 }, { "performance", 0, 1512, 945 }, { "balanced", 1, 1754, 1097 },
        { "quality", 2, 2016, 1260 },          { "ultra quality", 4, 2327, 1454 },
    };
    void *callback = NULL;
    call_method(parameters, SLOT(GET_POINTER), 3, P(parameters), P("DLSSOptimalSettingsCallback"), P(&callback));
    for (size_t k = 0; k < sizeof modes / sizeof modes[0]; k++) {
        set_int(parameters, "Width", 3024);
        set_int(parameters, "Height", 1890);
        set_int(parameters, "PerfQualityValue", modes[k].quality);
        // the game calls the address itself: a pointer to it stands in for a vtable
        void **callback_table = &callback;
        uint32_t answer = (uint32_t)call_method(&callback_table, 0, 1, P(parameters));
        unsigned width = get_uint(parameters, "OutWidth");
        unsigned height = get_uint(parameters, "OutHeight");
        printf("       %s renders at %ux%u\n", modes[k].name, width, height);
        check("the size DLSS asks for in this mode",
              answer == NGX_SUCCESS && width == modes[k].width && height == modes[k].height);
    }
}

#define FULL_WIDTH 640
#define FULL_HEIGHT 400
// per frame, in pixels of the render resolution
#define SPEED_X 1.3f
#define SPEED_Y -0.6f

// The picture, by place in full-resolution pixels: a fine weave of lines in two directions, a bright (HDR) block at
// the upper left and a dark one at the right, so that it is a different picture when mirrored or shifted.
static float picture(float x, float y) {
    if (x > 90 && x < 210 && y > 70 && y < 130)
        return 6.0f;
    if (x > 430 && x < 500 && y > 90 && y < 300)
        return 0.05f;
    return 0.5f + 0.2f * sinf(0.9f * x + 0.6f * y) + 0.2f * sinf(0.7f * x - 0.8f * y);
}

typedef struct {
    int render_width, render_height;
    int frames;
    float jitter_sign, motion_sign;   // 1 as the game gives them, -1 to see that the direction matters
    int masked;   // the mask that says not to use earlier frames, set everywhere
} UpscaleSettings;

static float halton(int index, int base) {
    float fraction = 1;
    float value = 0;
    for (; index; index /= base) {
        fraction /= (float)base;
        value += fraction * (float)(index % base);
    }
    return value;
}

static void upload(ID3D11Texture2D *texture, const void *pixels, size_t row_bytes) {
    call_method(context, METHOD(ID3D11DeviceContext, UpdateSubresource), 7, P(context), P(texture), (uint64_t)0,
                P(NULL), P(pixels), (uint64_t)row_bytes, (uint64_t)0);
}

static void release_texture(ID3D11Texture2D *texture) {
    if (texture)
        call_method(texture, METHOD(ID3D11Texture2D, Release), 1, P(texture));
}

// Draws the frames through a feature of its own and reads the last one's red channel into `result`.
static int upscale(void *parameters, const UpscaleSettings *settings, float *result) {
    int width = settings->render_width;
    int height = settings->render_height;
    size_t pixels = (size_t)(width * height);
    float scale_x = (float)FULL_WIDTH / (float)width;
    float scale_y = (float)FULL_HEIGHT / (float)height;
    UINT readable = D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D *color = make_sized_texture(width, height, DXGI_FORMAT_R32G32B32A32_FLOAT, D3D11_USAGE_DEFAULT,
                                                readable, 0);
    ID3D11Texture2D *depth = make_sized_texture(width, height, DXGI_FORMAT_R32_FLOAT, D3D11_USAGE_DEFAULT, readable, 0);
    ID3D11Texture2D *motion = make_sized_texture(width, height, DXGI_FORMAT_R32G32_FLOAT, D3D11_USAGE_DEFAULT,
                                                 readable, 0);
    ID3D11Texture2D *mask = make_sized_texture(width, height, DXGI_FORMAT_R8_UNORM, D3D11_USAGE_DEFAULT, readable, 0);
    ID3D11Texture2D *output = make_sized_texture(FULL_WIDTH, FULL_HEIGHT, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                                 D3D11_USAGE_DEFAULT, readable | D3D11_BIND_UNORDERED_ACCESS, 0);
    ID3D11Texture2D *copy = make_sized_texture(FULL_WIDTH, FULL_HEIGHT, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                               D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ);
    float *data = malloc(pixels * 4 * sizeof *data);
    void *feature = NULL;
    int right = color && depth && motion && mask && output && copy;

    for (size_t k = 0; k < pixels; k++)
        data[k] = 0.5f;
    upload(depth, data, (size_t)width * sizeof *data);
    memset(data, 0xFF, pixels);
    upload(mask, data, (size_t)width);
    // The game's motion vectors are where the point moved since the last frame, from -1 to 1 over the picture with
    // y up; the scales turn that into pixels from the new place to the old one, with y down.
    for (size_t k = 0; k < pixels; k++) {
        data[2 * k] = settings->motion_sign * 2 * SPEED_X / (float)width;
        data[2 * k + 1] = settings->motion_sign * -2 * SPEED_Y / (float)height;
    }
    upload(motion, data, (size_t)width * 2 * sizeof *data);

    set_int(parameters, "Width", width);
    set_int(parameters, "Height", height);
    set_int(parameters, "OutWidth", FULL_WIDTH);
    set_int(parameters, "OutHeight", FULL_HEIGHT);
    set_int(parameters, "DLSS.Feature.Create.Flags", DLSS_CREATE_FLAGS);
    right = right && NGX_CALL(NGX_CREATE_FEATURE, 4, P(context), (uint64_t)NGX_SUPER_SAMPLING, P(parameters),
                              P(&feature)) == NGX_SUCCESS && feature;

    set_resource(parameters, "Color", color);
    set_resource(parameters, "Output", output);
    set_resource(parameters, "Depth", depth);
    set_resource(parameters, "MotionVectors", motion);
    set_resource(parameters, "ExposureTexture", NULL);
    set_resource(parameters, "DLSS.Input.Bias.Current.Color.Mask", settings->masked ? mask : NULL);
    set_int(parameters, "Reset", 0);
    set_float(parameters, "MV.Scale.X", -0.5f * (float)width);
    set_float(parameters, "MV.Scale.Y", 0.5f * (float)height);
    set_float(parameters, "DLSS.Pre.Exposure", 1);
    set_int(parameters, "DLSS.Render.Subrect.Dimensions.Width", width);
    set_int(parameters, "DLSS.Render.Subrect.Dimensions.Height", height);
    for (int frame = 0; right && frame < settings->frames; frame++) {
        // the picture ends where picture() describes it, in the last frame
        float moved_x = SPEED_X * (float)(frame - settings->frames + 1);
        float moved_y = SPEED_Y * (float)(frame - settings->frames + 1);
        // jitter moves what is drawn to the right and down, in pixels of the render resolution
        float jitter_x = halton(frame % 32 + 1, 2) - 0.5f;
        float jitter_y = halton(frame % 32 + 1, 3) - 0.5f;
        for (int y = 0; y < height; y++)
            for (int x = 0; x < width; x++) {
                float value = picture(((float)x + 0.5f - jitter_x - moved_x) * scale_x,
                                      ((float)y + 0.5f - jitter_y - moved_y) * scale_y);
                float *pixel = data + 4 * (size_t)(y * width + x);
                pixel[0] = pixel[1] = pixel[2] = value;
                pixel[3] = 1;
            }
        upload(color, data, (size_t)width * 4 * sizeof *data);
        set_float(parameters, "Jitter.Offset.X", settings->jitter_sign * jitter_x);
        set_float(parameters, "Jitter.Offset.Y", settings->jitter_sign * jitter_y);
        right = NGX_CALL(NGX_EVALUATE_FEATURE, 4, P(context), P(feature), P(parameters), P(NULL)) == NGX_SUCCESS;
    }
    if (right) {
        D3D11_MAPPED_SUBRESOURCE mapped = { 0 };
        call_method(context, METHOD(ID3D11DeviceContext, CopyResource), 3, P(context), P(copy), P(output));
        call_method(context, METHOD(ID3D11DeviceContext, Map), 6, P(context), P(copy), (uint64_t)0,
                    (uint64_t)D3D11_MAP_READ, (uint64_t)0, P(&mapped));
        right = mapped.pData != NULL;
        for (int y = 0; right && y < FULL_HEIGHT; y++)
            for (int x = 0; x < FULL_WIDTH; x++)
                result[y * FULL_WIDTH + x] =
                    *((const __fp16 *)((char *)mapped.pData + y * (int)mapped.RowPitch) + 4 * x);
        if (right)
            call_method(context, METHOD(ID3D11DeviceContext, Unmap), 3, P(context), P(copy), (uint64_t)0);
    }
    if (feature)
        right = NGX_CALL(NGX_RELEASE_FEATURE, 1, P(feature)) == NGX_SUCCESS && right;
    free(data);
    ID3D11Texture2D *textures[] = { color, depth, motion, mask, output, copy };
    for (size_t k = 0; k < sizeof textures / sizeof textures[0]; k++)
        release_texture(textures[k]);
    return right;
}

// How far `result` is from the picture, on average, when the picture is moved by (shift_x, shift_y) pixels and
// mirrored. Only the inside counts: along the edges there were no earlier frames to use.
static double difference(const float *result, float shift_x, float shift_y, int mirror_x, int mirror_y) {
    double sum = 0;
    int count = 0;
    for (int y = 40; y < FULL_HEIGHT - 40; y++)
        for (int x = 40; x < FULL_WIDTH - 40; x++) {
            float from_x = (float)(mirror_x ? FULL_WIDTH - 1 - x : x) + 0.5f - shift_x;
            float from_y = (float)(mirror_y ? FULL_HEIGHT - 1 - y : y) + 0.5f - shift_y;
            sum += fabs((double)(result[y * FULL_WIDTH + x] - picture(from_x, from_y)));
            count++;
        }
    return sum / count;
}

static float result[FULL_WIDTH * FULL_HEIGHT];

static double upscaled_difference(void *parameters, const char *what, const UpscaleSettings *settings) {
    if (!upscale(parameters, settings, result)) {
        check(what, 0);
        return INFINITY;
    }
    double error = difference(result, 0, 0, 0, 0);
    printf("       %s: %.4f from the full-resolution picture on average\n", what, error);
    return error;
}

static void test_dlss_picture(void *parameters) {
    UpscaleSettings settings = { .render_width = FULL_WIDTH / 2, .render_height = FULL_HEIGHT / 2, .frames = 48,
                                 .jitter_sign = 1, .motion_sign = 1 };
    double right = upscaled_difference(parameters, "performance mode", &settings);
    check("DLSS draws the picture at the full resolution", right < 0.06);

    double nearest_shifted = INFINITY;
    for (int y = -1; y <= 1; y++)
        for (int x = -1; x <= 1; x++)
            if (x || y)
                nearest_shifted = fmin(nearest_shifted, difference(result, 0.5f * (float)x, 0.5f * (float)y, 0, 0));
    double nearest_mirrored = fmin(difference(result, 0, 0, 1, 1),
                                   fmin(difference(result, 0, 0, 1, 0), difference(result, 0, 0, 0, 1)));
    printf("       nearest when shifted by half a pixel: %.4f, when mirrored: %.4f\n", nearest_shifted,
           nearest_mirrored);
    check("without a shift of half a pixel in any direction", right < nearest_shifted);
    check("the right way up", right < 0.2 * nearest_mirrored);
    float bright = result[100 * FULL_WIDTH + 150];
    printf("       the block of brightness 6: %.3f\n", bright);
    check("and with its HDR brightness", fabsf(bright - 6.0f) < 0.1f);

    settings.jitter_sign = -1;
    double wrong_jitter = upscaled_difference(parameters, "jitter the other way", &settings);
    settings.jitter_sign = 1;
    settings.motion_sign = -1;
    double wrong_motion = upscaled_difference(parameters, "motion the other way", &settings);
    settings.motion_sign = 1;
    check("jitter and motion vectors count in the direction the game gives them",
          right < 0.7 * wrong_jitter && right < 0.7 * wrong_motion);

    // DXMT may give a new feature the scaler of an earlier one: here the last, whose wrong frames would show
    settings.frames = 1;
    double first_frame = upscaled_difference(parameters, "the first frame of a new feature", &settings);
    settings.frames = 48;
    check("a new feature doesn't use an earlier one's frames", first_frame < 1.5 * right);

    settings.masked = 1;
    double masked = upscaled_difference(parameters, "earlier frames masked out", &settings);
    settings.masked = 0;
    check("the game's mask reaches the scaler", masked > 1.1 * right);

    settings.render_width = FULL_WIDTH * 2 / 3;
    settings.render_height = FULL_HEIGHT * 2 / 3;
    check("quality mode, a feature of another size, is nearer",
          upscaled_difference(parameters, "quality mode", &settings) < right);
    settings.render_width = FULL_WIDTH / 3 + 1;
    settings.render_height = FULL_HEIGHT / 3 + 1;
    check("ultra performance mode draws too",
          upscaled_difference(parameters, "ultra performance mode", &settings) < wrong_jitter);

    void *feature = NULL;
    NGX_CALL(NGX_CREATE_FEATURE, 4, P(context), (uint64_t)NGX_SUPER_SAMPLING, P(parameters), P(&feature));
    set_resource(parameters, "Color", NULL);
    check("a feature without a picture to upscale fails",
          feature && NGX_CALL(NGX_EVALUATE_FEATURE, 4, P(context), P(feature), P(parameters), P(NULL)) != NGX_SUCCESS);
    if (feature)
        NGX_CALL(NGX_RELEASE_FEATURE, 1, P(feature));
}

static void test_dlss(void) {
    int filled = 1;
    for (int k = 0; k < NGX_FUNCTIONS; k++)
        filled = filled && ngx_table[k];
    check("the game's table of NGX functions is filled", filled);
    if (!filled)
        return;
    uint32_t initialized = NGX_CALL(NGX_INIT_EXT, 5, (uint64_t)1, P(u"C:\\Data"), P(device), (uint64_t)0x14, P(NULL));
    if (initialized == NGX_NOT_SUPPORTED) {
        printf("       this Mac has no MetalFX temporal scaler: DLSS isn't offered, and not tested\n");
        return;
    }
    check("NGX starts", initialized == NGX_SUCCESS);
    void *parameters = NULL;
    check("and hands out its parameters",
          NGX_CALL(NGX_GET_CAPABILITY_PARAMETERS, 1, P(&parameters)) == NGX_SUCCESS && parameters);
    if (!parameters)
        return;
    test_ngx_parameters(parameters);
    test_dlss_sizes(parameters);
    test_dlss_picture(parameters);
    check("NGX destroys its parameters", NGX_CALL(NGX_DESTROY_PARAMETERS, 1, P(parameters)) == NGX_SUCCESS);
}

int main(void) {
    setenv("DXMT_CONFIG", "d3d11.maxTessFactor=16", 1);
    test_device();
    check("the game's DXMT options come before the user's",
          !strcmp(getenv("DXMT_CONFIG"), "d3d11.maxTessFactor=8;d3d11.maxTessFactor=16"));
    if (device && context) {
        test_clear_and_read_back();
        test_float_argument();
        test_swap_chain();
        test_dlss();
    }
    test_dxgi();
    if (context)
        call_method(context, METHOD(ID3D11DeviceContext, Release), 1, P(context));
    if (device)
        call_method(device, METHOD(ID3D11Device, Release), 1, P(device));
    printf(problems ? "FAILED (%d)\n" : "all ok\n", problems);
    return problems ? 1 : 0;
}
