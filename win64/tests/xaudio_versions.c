// macOS, from the framework root:
// clang -I. -Iwin64/runtime -Wl,-undefined,dynamic_lookup win64/tests/xaudio_versions.c -o /tmp/xaudio_versions
// Only the ABI and reference-count paths run. A preallocated engine avoids starting an audio thread.
#define RT_XAUDIO2_8 1
#include "../runtime/xaudio2.c"
#include <assert.h>
const RtGame rt_game = { 0 };

uint64_t rt_host_fn(gfn fn, const char *name) {
    return G(fn);
}

void rt_log(const char *format, ...) {
}

int main(void) {
    Engine engine = { 0 };
    g_engine = &engine;
    uint64_t out = 0;
    uint32_t clsid = 0x5A508685;
    CPU cpu = { 0 };
    cpu.rcx = G(&out);
    I_xaudio2_8_dll_XAudio2Create(&cpu);
    assert(cpu.rax == S_OK && out == G(&engine));
    assert(engine.vtbl == G(engine29_vtable));
    assert(engine29_vtable[5] == engine_vtable[8]);
    assert(xaudio2_cocreate(G(&clsid), 0, G(&out)) == E_NOINTERFACE);
    assert(!out && engine.refs == 1);
    cpu.rcx = G(&engine);
    e_Release(&cpu);
    assert(xaudio2_cocreate(G(&clsid), 0, G(&out)) == S_OK);
    assert(engine.vtbl == G(engine_vtable) && !version_2_9 && engine.running);
    cpu.rcx = G(&out);
    I_xaudio2_8_dll_XAudio2Create(&cpu);
    assert(cpu.rax == XAUDIO2_E_INVALID_CALL && !out);
    assert(engine.vtbl == G(engine_vtable) && engine.refs == 1);
    return 0;
}
