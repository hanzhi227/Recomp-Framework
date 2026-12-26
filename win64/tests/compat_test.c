// Checks win32_compat.c without a game: INI files, tokenizers, _itoa and <random>'s multi-precision helpers.
//   clang -arch arm64 -I../runtime -I../.. compat_test.c ../runtime/win32_compat.c -o /tmp/compat_test && /tmp/compat_test
// Run from win64/tests with clang -arch arm64 -I../runtime -I../.. -fsanitize=address,undefined -Wl,-dead_strip
// compat_test.c ../runtime/{win32_compat,version_info,ucrt_stdio,sockets}.c -o /tmp/compat_test && /tmp/compat_test
#include "rt.h"
#include <assert.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>

// what win32_compat.c needs from the rest of the runtime
void rt_log(const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    vfprintf(stderr, format, arguments);
    va_end(arguments);
}
void set_last_error(uint32_t error) {
}
#include <errno.h>
static int guest_errno;
void ucrt_set_errno(int error) {
    guest_errno = error;
}
char *rt_host_path(const char *path) {
    return strdup(path);
}
const char *rt_guest_env(const char *name) {
    return strcmp(name, "TEMP") ? NULL : "C:\\Temp";
}
char *w16_to_utf8(const uint16_t *text) {
    abort();   // malformed text must be rejected before conversion
}
size_t w16len(const uint16_t *text) {
    size_t length = 0;
    while (text[length])
        length++;
    return length;
}
void I_kernel32_dll_GetModuleFileNameA(CPU *c) {
}
void I_ole32_dll_CoCreateGuid(CPU *c) {
}
void I_api_ms_win_crt_math_l1_1_0_dll__fdclass(CPU *c) {
}

void I_kernel32_dll_GetPrivateProfileStringA(CPU *c);
void I_kernel32_dll_WritePrivateProfileStringA(CPU *c);
void I_kernel32_dll_ExpandEnvironmentStringsA(CPU *c);
void I_api_ms_win_crt_convert_l1_1_0_dll__itoa(CPU *c);
void I_api_ms_win_crt_string_l1_1_0_dll_wcstok(CPU *c);
void I_msvcp140_dll___MP_Add_std__YAXQEA_K_K_Z(CPU *c);
void I_msvcp140_dll___MP_Get_std__YA_KQEA_K_Z(CPU *c);
void I_msvcp140_dll___MP_Mul_std__YAXQEA_K_K1_Z(CPU *c);
void I_msvcp140_dll___MP_Rem_std__YAXQEA_K_K_Z(CPU *c);

static CPU cpu;
static uint64_t stack[16];
static char path[] = "/tmp/compat_test_XXXXXX";

static uint64_t call(void (*shim)(CPU *), uint64_t a, uint64_t b, uint64_t d, uint64_t e) {
    cpu.rsp = G(stack);
    cpu.rcx = a;
    cpu.rdx = b;
    cpu.r8 = d;
    cpu.r9 = e;
    shim(&cpu);
    return cpu.rax;
}
static void ini_set(const char *section, const char *key, const char *value) {
    assert(call(I_kernel32_dll_WritePrivateProfileStringA, G(section), G(key), G(value), G(path)) == 1);
}
static void ini_expect(const char *section, const char *key, const char *expected) {
    char buffer[32];
    stack[5] = sizeof buffer;
    stack[6] = G(path);
    uint64_t length = call(I_kernel32_dll_GetPrivateProfileStringA, G(section), G(key), G("none"), G(buffer));
    assert(length == strlen(expected) && !strcmp(buffer, expected));
}

int ucrt_errno_from_host(int error) {
    return error;
}
#define STDIO(name) I_api_ms_win_crt_stdio_l1_1_0_dll_##name
void STDIO(fopen)(CPU *);
void STDIO(fwrite)(CPU *);
void STDIO(freopen)(CPU *);
void STDIO(fclose)(CPU *);
void STDIO(_open)(CPU *);
void STDIO(_telli64)(CPU *);

static void test_stdio(void) {
    assert(call(STDIO(_open), 0, 0, 0, 0) == UINT32_MAX && guest_errno == EINVAL);
    assert(call(STDIO(_open), G(path), 3, 0, 0) == UINT32_MAX && guest_errno == EINVAL);
    assert(call(STDIO(_telli64), -1, 0, 0, 0) == UINT64_MAX && guest_errno == EBADF);
    uint64_t stream = call(STDIO(fopen), G(path), G("wb"), 0, 0);
    assert(stream);
    assert(!call(STDIO(freopen), 0, G("wb"), stream, 0) && guest_errno == EBADF);
    assert(!call(STDIO(freopen), G(path), 0, stream, 0) && guest_errno == EINVAL);
    assert(call(STDIO(fwrite), G("old"), 1, 3, stream) == 3);
    assert(call(STDIO(freopen), G(path), G("wb"), stream, 0) == stream);
    assert(!call(STDIO(fclose), stream, 0, 0, 0));
    FILE *file = fopen(path, "rb");
    assert(file && fgetc(file) == EOF);
    fclose(file);
}

void I_version_dll_GetFileVersionInfoSizeA(CPU *);
void I_version_dll_GetFileVersionInfoA(CPU *);
void I_version_dll_VerQueryValueA(CPU *);

static void test_version_file(void) {
    uint8_t pe[1024] = { 'M', 'Z' };
    wr32(G(pe + 60), 64);
    wr32(G(pe + 64), 0x4550);
    wr16(G(pe + 70), 1);
    wr16(G(pe + 84), 240);
    wr16(G(pe + 88), 0x20b);
    wr32(G(pe + 216), 4096);
    wr32(G(pe + 340), 4096);
    wr32(G(pe + 344), 512);
    wr32(G(pe + 348), 512);
    for (int i = 0; i < 3; i++) {
        uint8_t *directory = pe + 512 + i * 24;
        wr16(G(directory + 14), 1);
        wr32(G(directory + 16), i ? 1 : 16);
        wr32(G(directory + 20), i == 2 ? 72 : 0x80000000u + 24 * (i + 1));
    }
    wr32(G(pe + 584), 4096 + 128);
    wr32(G(pe + 588), 92);
    wr16(G(pe + 640), 92);
    wr16(G(pe + 642), 52);
    memcpy(pe + 646, u"VS_VERSION_INFO", 32);
    wr32(G(pe + 680), 0xfeef04bd);
    FILE *file = fopen(path, "wb");
    assert(file && fwrite(pe, 1, sizeof pe, file) == sizeof pe);
    fclose(file);
    uint8_t data[92];
    assert(call(I_version_dll_GetFileVersionInfoSizeA, G(path), 0, 0, 0) == sizeof data);
    assert(!call(I_version_dll_GetFileVersionInfoA, G(path), 0, 91, G(data)));
    assert(!call(I_version_dll_GetFileVersionInfoA, G(path), 0, 92, 0));
    assert(call(I_version_dll_GetFileVersionInfoA, G(path), 0, 92, G(data)));
    uint64_t value;
    uint32_t length;
    assert(call(I_version_dll_VerQueryValueA, G(data), G("\\"), G(&value), G(&length)));
    assert(length == 52 && rd32(value) == 0xfeef04bd);
}

static void test_ini(void) {
    close(mkstemp(path));
    test_version_file();
    test_stdio();
    char fallback[8];
    stack[5] = sizeof fallback;
    stack[6] = 0;
    assert(call(I_kernel32_dll_GetPrivateProfileStringA, G("A"), G("B"), G("abc  "), G(fallback)) == 3);
    assert(!strcmp(fallback, "abc"));
    ini_expect("Video", "Width", "none");
    ini_set("Video", "Width", "1920");
    ini_set("Audio", "Volume", "7");
    ini_set("video", "Height", "1200");   // into the first section, in the middle of the file
    ini_set("Video", "WIDTH", "2560");
    ini_expect("Video", "width", "2560");
    ini_expect("Video", "Height", "1200");
    ini_expect("Audio", "Volume", "7");
    ini_expect("Audio", "Width", "none");   // another section's key
    ini_set("Video", "Width", NULL);
    ini_expect("Video", "Width", "none");
    ini_expect("Video", "Height", "1200");
    FILE *file = fopen(path, "w");
    fputs("; note=1\n[ A ]\n  name = \"two words\"  \nlast=no line end", file);
    fclose(file);
    ini_expect("A", "name", "two words");
    ini_expect("A", "last", "no line end");
    ini_expect("A", "; note", "none");
    ini_set("A", "more", "1");
    ini_expect("A", "last", "no line end");
    ini_expect("A", "more", "1");
    unlink(path);
}

static void test_text(void) {
    char buffer[40];
    assert(call(I_kernel32_dll_ExpandEnvironmentStringsA, G("100% %TEMP%\\%NO%"), G(buffer), sizeof buffer, 0) == 18);
    assert(!strcmp(buffer, "100% C:\\Temp\\%NO%"));
    call(I_api_ms_win_crt_convert_l1_1_0_dll__itoa, 0x80000000, G(buffer), 10, 0);
    assert(!strcmp(buffer, "-2147483648"));
    call(I_api_ms_win_crt_convert_l1_1_0_dll__itoa, 0xFFFFFFFF, G(buffer), 16, 0);
    assert(!strcmp(buffer, "ffffffff"));
    uint16_t text[] = u",,ab,c";
    uint64_t context = 0;
    uint64_t token = call(I_api_ms_win_crt_string_l1_1_0_dll_wcstok, G(text), G(u","), G(&context), 0);
    assert(token == G(text + 2) && w16len(PTR(token)) == 2);
    token = call(I_api_ms_win_crt_string_l1_1_0_dll_wcstok, 0, G(u","), G(&context), 0);
    assert(token == G(text + 5));
    assert(!call(I_api_ms_win_crt_string_l1_1_0_dll_wcstok, 0, G(u","), G(&context), 0));
}

static void test_multi_precision(void) {
    uint64_t number[5];
    uint64_t a = 0xFEDCBA9876543210ull;
    uint64_t b = 0xF0F0F0F0F0F0F0F1ull;
    uint64_t divisor = 0xFFFFFFFFFFFFFFC5ull;
    unsigned __int128 expected = (unsigned __int128)a * b + ~0ull;
    call(I_msvcp140_dll___MP_Mul_std__YAXQEA_K_K1_Z, G(number), a, b, 0);
    call(I_msvcp140_dll___MP_Add_std__YAXQEA_K_K_Z, G(number), ~0ull, 0, 0);
    assert(call(I_msvcp140_dll___MP_Get_std__YA_KQEA_K_Z, G(number), 0, 0, 0) == (uint64_t)expected);
    call(I_msvcp140_dll___MP_Rem_std__YAXQEA_K_K_Z, G(number), divisor, 0, 0);
    assert(call(I_msvcp140_dll___MP_Get_std__YA_KQEA_K_Z, G(number), 0, 0, 0) == (uint64_t)(expected % divisor));
}

void I_api_ms_win_crt_filesystem_l1_1_0_dll__splitpath_s(CPU *c);

static void test_bounds(void) {
    uint16_t block[] = { 10, 3, 0, 0, 'a' };
    uint64_t result;
    uint32_t length;
    assert(!call(I_version_dll_VerQueryValueA, G(block), G("\\"), G(&result), G(&length)));
    block[1] = 1;
    block[2] = 1;
    assert(!call(I_version_dll_VerQueryValueA, G(block), G("\\"), G(&result), G(&length)));
    block[4] = 0;
    assert(!call(I_version_dll_VerQueryValueA, G(block), 0, G(&result), G(&length)));
    char drive[3] = "xx";
    memset(stack, 0, sizeof stack);
    stack[5] = 1;
    assert(call(I_api_ms_win_crt_filesystem_l1_1_0_dll__splitpath_s, G("C:x"), G(drive), 3, 0) == EINVAL);
    assert(!drive[0] && guest_errno == EINVAL);
    stack[5] = 0;
    assert(call(I_api_ms_win_crt_filesystem_l1_1_0_dll__splitpath_s, G("C:x"), G(drive), 2, 0) == ERANGE);
    assert(!drive[0] && guest_errno == ERANGE);
}

int main(void) {
    test_bounds();
    test_ini();
    test_text();
    test_multi_precision();
    fprintf(stderr, "compat_test: ok\n");
    return 0;
}
