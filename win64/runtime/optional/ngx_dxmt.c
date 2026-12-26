// NVIDIA's NGX for a game with DLSS super resolution, on DXMT: its nvngx library (DXMT_NVNGX = 1, dxmt/dxmt.mk)
// has the NGX functions and draws them with Apple's MetalFX temporal scaler.
//
// A game has NVIDIA's NGX library linked into it. That looks for the driver's nvngx.dll, checks its signature, and
// keeps the addresses of its functions in a table. With the table filled it uses the functions and looks for
// nothing, so this file fills it (rt_game.ngx_functions) as soon as DXMT is loaded. The game goes on seeing the
// Mac's own graphics card: NGX is what answers whether there is DLSS.
//
// The game asks and is answered through NVSDK_NGX_Parameter objects: DXMT's own, whose methods and callbacks are
// arm64 functions the Direct3D 11 bridge calls for the game (d3d11_dxmt.h).
//
// What the scaler does without: sharpness, which MetalFX has no setting for, and frame generation.
#include <dlfcn.h>
#include <limits.h>
#include <stdio.h>
#include "d3d11_dxmt.h"
#include "game.h"
#include "rt.h"

#define NGX_SUCCESS 1u
#define NGX_FAIL 0xBAD00000u

typedef uint32_t (*InitFunction)(unsigned long long, const wchar_t *, void *, unsigned, const void *);
typedef uint32_t (*ScratchSizeFunction)(uint32_t, void *, void *);
typedef uint32_t (*CreateFeatureFunction)(void *, uint32_t, void *, void *);
typedef uint32_t (*EvaluateFeatureFunction)(void *, void *, void *, void *);
typedef uint32_t (*PointerFunction)(void *);

static InitFunction host_init;
static ScratchSizeFunction host_get_scratch_size;
static CreateFeatureFunction host_create_feature;
static EvaluateFeatureFunction host_evaluate_feature;
static PointerFunction host_release_feature;
static PointerFunction host_get_parameters;
static PointerFunction host_allocate_parameters;
static PointerFunction host_get_capability_parameters;
static PointerFunction host_destroy_parameters;

// ---------------- the parameters object ----------------

static void set_integer_or_pointer(CPU *c, uint64_t target) {
    ((void (*)(void *, const char *, uint64_t))target)(PTR(A0), PTR(A1), A2);
}

static void set_float(CPU *c, uint64_t target) {
    ((void (*)(void *, const char *, float))target)(PTR(A0), PTR(A1), c->xmm[2].f[0]);
}

static void set_double(CPU *c, uint64_t target) {
    ((void (*)(void *, const char *, double))target)(PTR(A0), PTR(A1), c->xmm[2].d[0]);
}

static void get_value(CPU *c, uint64_t target) {
    RET(((uint32_t (*)(void *, const char *, void *))target)(PTR(A0), PTR(A1), PTR(A2)));
}

static void call_with_parameters(CPU *c, uint64_t target) {
    RET(((PointerFunction)target)(PTR(A0)));
}

// In vtable order: DXMT declares the methods in the order NVIDIA's Windows library has them (its nvngx.hpp).
static const BridgeMethod parameter_methods[] = {
    { "NVSDK_NGX_Parameter::Set(void *)", set_integer_or_pointer },
    { "NVSDK_NGX_Parameter::Set(ID3D12Resource *)", set_integer_or_pointer },
    { "NVSDK_NGX_Parameter::Set(ID3D11Resource *)", set_integer_or_pointer },
    { "NVSDK_NGX_Parameter::Set(int)", set_integer_or_pointer },
    { "NVSDK_NGX_Parameter::Set(unsigned)", set_integer_or_pointer },
    { "NVSDK_NGX_Parameter::Set(double)", set_double },
    { "NVSDK_NGX_Parameter::Set(float)", set_float },
    { "NVSDK_NGX_Parameter::Set(unsigned long long)", set_integer_or_pointer },
    { "NVSDK_NGX_Parameter::Get(void **)", get_value },
    { "NVSDK_NGX_Parameter::Get(ID3D12Resource **)", get_value },
    { "NVSDK_NGX_Parameter::Get(ID3D11Resource **)", get_value },
    { "NVSDK_NGX_Parameter::Get(int *)", get_value },
    { "NVSDK_NGX_Parameter::Get(unsigned *)", get_value },
    { "NVSDK_NGX_Parameter::Get(double *)", get_value },
    { "NVSDK_NGX_Parameter::Get(float *)", get_value },
    { "NVSDK_NGX_Parameter::Get(unsigned long long *)", get_value },
    { "NVSDK_NGX_Parameter::Reset()", call_with_parameters },
};
#define METHOD_GET_POINTER 8

// The game calls these at the address it finds in the parameters.
static const char *const callback_names[] = { "DLSSOptimalSettingsCallback", "DLSSGetStatsCallback" };
static const BridgeMethod callback_method = { "NGX callback", call_with_parameters };

static void learn_parameters(void *parameters) {
    void **vtable = *(void ***)parameters;
    for (size_t k = 0; k < sizeof parameter_methods / sizeof parameter_methods[0]; k++)
        rt_dxmt_learn_function(vtable[k], &parameter_methods[k]);
    uint32_t (*get_pointer)(void *, const char *, void **) =
        (uint32_t (*)(void *, const char *, void **))vtable[METHOD_GET_POINTER];
    for (size_t k = 0; k < sizeof callback_names / sizeof callback_names[0]; k++) {
        void *callback = NULL;
        if (get_pointer(parameters, callback_names[k], &callback) == NGX_SUCCESS && callback)
            rt_dxmt_learn_function(callback, &callback_method);
    }
}

static void hand_out_parameters(CPU *c, PointerFunction make) {
    void **parameters = PTR(A0);
    uint32_t result = make(parameters);
    if (result == NGX_SUCCESS)
        learn_parameters(*parameters);
    RET(result);
}

// ---------------- the functions in the game's table ----------------

// Of what the three ways to initialize are given, DXMT needs the device alone.
static void initialize(CPU *c, uint64_t device) {
    uint32_t result = host_init(0, NULL, PTR(device), 0, NULL);
    rt_log("[ngx] DLSS super resolution on MetalFX: %s\n",
           result == NGX_SUCCESS ? "available" : "not supported by this Mac");
    RET(result);
}

// (application, data folder, device, feature info, SDK version)
static void ngx_Init(CPU *c) {
    initialize(c, A2);
}

// (application, data folder, device, SDK version, feature info)
static void ngx_Init_Ext(CPU *c) {
    initialize(c, A2);
}

// (project, engine type, engine version, data folder, device, SDK version, feature info)
static void ngx_Init_ProjectID(CPU *c) {
    initialize(c, AN(4));
}

// There is nothing to shut down. After a success NVIDIA's library empties the table, and a game that initializes
// NGX again would not find the functions. A failure leaves the table as it is.
static void ngx_Shutdown(CPU *c) {
    RET(NGX_FAIL);
}

static void ngx_GetScratchBufferSize(CPU *c) {
    RET(host_get_scratch_size((uint32_t)A0, PTR(A1), PTR(A2)));
}

static void ngx_GetParameters(CPU *c) {
    hand_out_parameters(c, host_get_parameters);
}

static void ngx_CreateFeature(CPU *c) {
    uint32_t result = host_create_feature(PTR(A0), (uint32_t)A1, PTR(A2), PTR(A3));
    if (result != NGX_SUCCESS)
        rt_log("[ngx] creating feature %u failed: 0x%08x\n", (uint32_t)A1, result);
    RET(result);
}

static void ngx_EvaluateFeature(CPU *c) {
    uint32_t result = host_evaluate_feature(PTR(A0), PTR(A1), PTR(A2), NULL);
    if (result != NGX_SUCCESS)
        rt_log("[ngx] evaluating a feature failed: 0x%08x\n", result);
    RET(result);
}

static void ngx_ReleaseFeature(CPU *c) {
    RET(host_release_feature(PTR(A0)));
}

static void ngx_AllocateParameters(CPU *c) {
    hand_out_parameters(c, host_allocate_parameters);
}

static void ngx_GetCapabilityParameters(CPU *c) {
    hand_out_parameters(c, host_get_capability_parameters);
}

static void ngx_DestroyParameters(CPU *c) {
    RET(host_destroy_parameters(PTR(A0)));
}

// In the table's order.
static const struct {
    const char *name;
    gfn function;
} table_functions[] = {
    { "NVSDK_NGX_D3D11_Init", ngx_Init },
    { "NVSDK_NGX_D3D11_Init_Ext", ngx_Init_Ext },
    { "NVSDK_NGX_D3D11_Init_ProjectID", ngx_Init_ProjectID },
    { "NVSDK_NGX_D3D11_Shutdown", ngx_Shutdown },
    { "NVSDK_NGX_D3D11_Shutdown1", ngx_Shutdown },
    { "NVSDK_NGX_D3D11_GetScratchBufferSize", ngx_GetScratchBufferSize },
    { "NVSDK_NGX_D3D11_GetParameters", ngx_GetParameters },
    { "NVSDK_NGX_D3D11_CreateFeature", ngx_CreateFeature },
    { "NVSDK_NGX_D3D11_EvaluateFeature", ngx_EvaluateFeature },
    { "NVSDK_NGX_D3D11_ReleaseFeature", ngx_ReleaseFeature },
    { "NVSDK_NGX_D3D11_AllocateParameters", ngx_AllocateParameters },
    { "NVSDK_NGX_D3D11_GetCapabilityParameters", ngx_GetCapabilityParameters },
    { "NVSDK_NGX_D3D11_DestroyParameters", ngx_DestroyParameters },
};

void rt_ngx_install(const char *dxmt_folder) {
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%s/nvngx.dylib", dxmt_folder);
    void *library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!library) {
        rt_log("[ngx] no DLSS (built without DXMT_NVNGX = 1?): %s\n", dlerror());
        return;
    }
    host_init = (InitFunction)dlsym(library, "NVSDK_NGX_D3D11_Init_Ext");
    host_get_scratch_size = (ScratchSizeFunction)dlsym(library, "NVSDK_NGX_D3D11_GetScratchBufferSize");
    host_create_feature = (CreateFeatureFunction)dlsym(library, "NVSDK_NGX_D3D11_CreateFeature");
    host_evaluate_feature = (EvaluateFeatureFunction)dlsym(library, "NVSDK_NGX_D3D11_EvaluateFeature");
    host_release_feature = (PointerFunction)dlsym(library, "NVSDK_NGX_D3D11_ReleaseFeature");
    host_get_parameters = (PointerFunction)dlsym(library, "NVSDK_NGX_D3D11_GetParameters");
    host_allocate_parameters = (PointerFunction)dlsym(library, "NVSDK_NGX_D3D11_AllocateParameters");
    host_get_capability_parameters = (PointerFunction)dlsym(library, "NVSDK_NGX_D3D11_GetCapabilityParameters");
    host_destroy_parameters = (PointerFunction)dlsym(library, "NVSDK_NGX_D3D11_DestroyParameters");
    if (!host_init || !host_get_scratch_size || !host_create_feature || !host_evaluate_feature ||
        !host_release_feature || !host_get_parameters || !host_allocate_parameters ||
        !host_get_capability_parameters || !host_destroy_parameters) {
        rt_log("[ngx] no DLSS: %s lacks a function\n", path);
        return;
    }
    for (size_t k = 0; k < sizeof table_functions / sizeof table_functions[0]; k++)
        wr64(rt_game.ngx_functions + 8 * k, rt_host_fn(table_functions[k].function, table_functions[k].name));
}
