// What the other files that use DXMT's libraries get from the Direct3D 11 bridge (d3d11_dxmt.c).
#pragma once
#include "rt.h"

// Calls `target`, an arm64 function, with the arguments of the game's Win64 call.
typedef void (*BridgeShim)(CPU *c, uint64_t target);

typedef struct {
    const char *name;   // "ID3D11Device::CreateBuffer"
    BridgeShim shim;
} BridgeMethod;

// Makes an arm64 function callable by the game at its own address, which the game gets from a vtable or a pointer.
void rt_dxmt_learn_function(void *function, const BridgeMethod *method);
