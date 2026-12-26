// Win32 and C runtime functions first needed by God of War: INI files, the ANSI forms of functions that already had
// a wide one, tokenizers, and the multi-precision helpers of MSVC's <random>.
#include "rt.h"
#include "ucrt.h"
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <string.h>
#include <strings.h>

#define CRT(set, name) void I_api_ms_win_crt_##set##_l1_1_0_dll_##name(CPU *c)

#define ERROR_FILE_NOT_FOUND 2
#define ERROR_ACCESS_DENIED 5
#define ERROR_INVALID_HANDLE 6
#define ERROR_NOT_SUPPORTED 50
#define ERROR_INSUFFICIENT_BUFFER 122
#define ERROR_NO_SUCH_PRIVILEGE 1313

// ---------------- INI files (GetPrivateProfileString, WritePrivateProfileString) ----------------
// Section and key names ignore case, and spaces around names and values don't count, as on Windows.
static pthread_mutex_t ini_lock = PTHREAD_MUTEX_INITIALIZER;

typedef struct {
    char *text;
    size_t length;
} Text;

static void text_add(Text *text, const char *bytes, size_t count) {
    text->text = realloc(text->text, text->length + count + 1);
    memcpy(text->text + text->length, bytes, count);
    text->length += count;
    text->text[text->length] = 0;
}

// the whole file, or an empty text when it can't be read
static Text ini_read(const char *host_path) {
    Text text = { calloc(1, 1), 0 };
    FILE *file = host_path ? fopen(host_path, "rb") : NULL;
    if (!file)
        return text;
    char block[4096];
    size_t count;
    while ((count = fread(block, 1, sizeof block, file)) > 0)
        text_add(&text, block, count);
    fclose(file);
    return text;
}

static void trim(const char **start, size_t *length) {
    while (*length && isspace((unsigned char)**start)) {
        (*start)++;
        (*length)--;
    }
    while (*length && isspace((unsigned char)(*start)[*length - 1]))
        (*length)--;
}

static int same_name(const char *start, size_t length, const char *name) {
    size_t name_length = strlen(name);
    trim(&name, &name_length);
    return length == name_length && !strncasecmp(start, name, length);
}

typedef enum { INI_OTHER, INI_SECTION, INI_KEY } IniKind;
typedef struct {
    IniKind kind;
    const char *start;   // the whole line, with its line end up to next
    const char *next;
    const char *name;   // the section's or the key's
    size_t name_length;
    const char *value;
    size_t value_length;
} IniLine;

static IniLine ini_line(const char *start) {
    IniLine line = { .kind = INI_OTHER, .start = start };
    size_t length = strcspn(start, "\r\n");
    line.next = start + length;
    line.next += strspn(line.next, "\r");
    if (*line.next == '\n')
        line.next++;
    const char *text = start;
    trim(&text, &length);
    if (!length || *text == ';')
        return line;
    if (*text == '[') {
        const char *close = memchr(text, ']', length);
        line.kind = INI_SECTION;
        line.name = text + 1;
        line.name_length = close ? (size_t)(close - line.name) : length - 1;
        trim(&line.name, &line.name_length);
        return line;
    }
    const char *equals = memchr(text, '=', length);
    if (!equals)
        return line;
    line.kind = INI_KEY;
    line.name = text;
    line.name_length = (size_t)(equals - text);
    trim(&line.name, &line.name_length);
    line.value = equals + 1;
    line.value_length = (size_t)(text + length - line.value);
    trim(&line.value, &line.value_length);
    return line;
}

// The key's line in the section. *section_end: where a new key of the section goes (after its last line that isn't
// blank), or NULL when the file has no such section.
static int ini_find(const char *text, const char *section, const char *key, IniLine *found, const char **section_end) {
    int inside = 0;
    *section_end = NULL;
    while (*text) {
        IniLine line = ini_line(text);
        if (line.kind == INI_SECTION) {
            if (inside)
                return 0;
            inside = same_name(line.name, line.name_length, section);
        }
        if (inside && line.kind != INI_OTHER)
            *section_end = line.next;
        if (inside && key && line.kind == INI_KEY && same_name(line.name, line.name_length, key)) {
            *found = line;
            return 1;
        }
        text = line.next;
    }
    return 0;
}

// copies what fits, always terminated; the length written, or capacity - 1 when it was cut short
static uint32_t put_value(uint64_t buffer, uint32_t capacity, const char *value, size_t length) {
    if (!buffer || !capacity)
        return 0;
    if (length > capacity - 1)
        length = capacity - 1;
    memcpy(PTR(buffer), value, length);
    ((char *)PTR(buffer))[length] = 0;
    return (uint32_t)length;
}

// GetPrivateProfileStringA(section, key, default, buffer, size, file). Listing the sections or keys (a NULL section
// or key) isn't supported: it finds none.
void I_kernel32_dll_GetPrivateProfileStringA(CPU *c) {
    const char *section = PTR(A0);
    const char *key = PTR(A1);
    const char *fallback = A2 ? PTR(A2) : "";
    uint64_t buffer = A3;
    uint32_t capacity = (uint32_t)AN(4);
    if (!section || !key) {
        rt_log("[win32] GetPrivateProfileString: listing sections or keys isn't supported\n");
        RET(put_value(buffer, capacity, "", 0));
        return;
    }
    char *host_path = AN(5) ? rt_host_path(PTR(AN(5))) : NULL;
    pthread_mutex_lock(&ini_lock);
    Text text = ini_read(host_path);
    pthread_mutex_unlock(&ini_lock);
    IniLine line;
    const char *section_end;
    uint32_t written;
    if (ini_find(text.text, section, key, &line, &section_end)) {
        char quote = line.value_length > 1 ? line.value[0] : 0;
        if ((quote == '"' || quote == '\'') && line.value[line.value_length - 1] == quote) {
            line.value++;
            line.value_length -= 2;
        }
        written = put_value(buffer, capacity, line.value, line.value_length);
    } else {
        size_t length = strlen(fallback);
        while (length && fallback[length - 1] == ' ')
            length--;
        written = put_value(buffer, capacity, fallback, length);
    }
    free(text.text);
    free(host_path);
    RET(written);
}

// writes beside the file and renames, so that a crash can't leave half a settings file
static int replace_file(const char *host_path, const Text *text) {
    char *temporary;
    if (asprintf(&temporary, "%s.tmp", host_path) < 0)
        return 0;
    FILE *file = fopen(temporary, "wb");
    int written = 0;
    if (file) {
        written = fwrite(text->text, 1, text->length, file) == text->length;
        written = !fclose(file) && written && !rename(temporary, host_path);
        if (!written)
            remove(temporary);
    }
    free(temporary);
    return written;
}

// WritePrivateProfileStringA(section, key, value, file). A NULL value removes the key. Removing a whole section (a
// NULL key) isn't supported.
void I_kernel32_dll_WritePrivateProfileStringA(CPU *c) {
    const char *section = PTR(A0);
    const char *key = PTR(A1);
    const char *value = PTR(A2);
    char *host_path = A3 ? rt_host_path(PTR(A3)) : NULL;
    if (!section || !key || !host_path) {
        set_last_error(host_path ? ERROR_NOT_SUPPORTED : ERROR_FILE_NOT_FOUND);
        free(host_path);
        RET(0);
        return;
    }
    pthread_mutex_lock(&ini_lock);
    Text old = ini_read(host_path);
    Text new = { calloc(1, 1), 0 };
    IniLine line;
    const char *section_end;
    int found = ini_find(old.text, section, key, &line, &section_end);
    const char *before_end = found ? line.start : section_end ? section_end : old.text + old.length;
    const char *after = found ? line.next : before_end;
    text_add(&new, old.text, (size_t)(before_end - old.text));
    if (value) {
        if (new.length && new.text[new.length - 1] != '\n')
            text_add(&new, "\r\n", 2);
        if (!found && !section_end) {
            text_add(&new, "[", 1);
            text_add(&new, section, strlen(section));
            text_add(&new, "]\r\n", 3);
        }
        text_add(&new, key, strlen(key));
        text_add(&new, "=", 1);
        text_add(&new, value, strlen(value));
        text_add(&new, "\r\n", 2);
    }
    text_add(&new, after, strlen(after));
    int written = replace_file(host_path, &new);
    pthread_mutex_unlock(&ini_lock);
    if (!written)
        set_last_error(ERROR_ACCESS_DENIED);
    free(old.text);
    free(new.text);
    free(host_path);
    RET(written);
}

// ---------------- kernel32, advapi32 ----------------
void I_kernel32_dll_lstrlenW(CPU *c) {
    RET(A0 ? w16len(PTR(A0)) : 0);
}

// ExpandEnvironmentStringsA(source, buffer, size): the length with its terminator, whether or not it fitted
void I_kernel32_dll_ExpandEnvironmentStringsA(CPU *c) {
    Text result = { calloc(1, 1), 0 };
    const char *cursor = PTR(A0);
    while (*cursor) {
        const char *close = *cursor == '%' ? strchr(cursor + 1, '%') : NULL;
        char *name = close ? strndup(cursor + 1, (size_t)(close - cursor - 1)) : NULL;
        const char *value = name ? rt_guest_env(name) : NULL;
        free(name);
        if (value) {
            text_add(&result, value, strlen(value));
            cursor = close + 1;
        } else {
            text_add(&result, cursor, 1);   // a % that names no variable stays as it is
            cursor++;
        }
    }
    put_value(A1, (uint32_t)A2, result.text, result.length);
    RET((uint32_t)result.length + 1);
    free(result.text);
}

void I_kernel32_dll_GetModuleFileNameA(CPU *c);
// QueryFullProcessImageNameA(process, flags, name, *size): only this process is known
void I_kernel32_dll_QueryFullProcessImageNameA(CPU *c) {
    uint64_t size_pointer = A3;
    uint32_t capacity = rd32(size_pointer);
    c->rcx = 0;
    c->rdx = A2;
    c->r8 = capacity;
    I_kernel32_dll_GetModuleFileNameA(c);
    uint32_t length = (uint32_t)c->rax;
    if (!length || length >= capacity) {
        set_last_error(ERROR_INSUFFICIENT_BUFFER);
        RET(0);
        return;
    }
    wr32(size_pointer, length);
    RET(1);
}

// The state is only remembered: whether the display may sleep is the host's decision (host/macos/screen.m).
#define ES_CONTINUOUS 0x80000000u
void I_kernel32_dll_SetThreadExecutionState(CPU *c) {
    static __thread uint32_t state = ES_CONTINUOUS;
    uint32_t previous = state;
    if ((uint32_t)A0 & ES_CONTINUOUS)
        state = (uint32_t)A0;
    RET(previous);
}

// as GetThreadContext (win32_more.c): a translated thread has no x86 context to change
void I_kernel32_dll_SetThreadContext(CPU *c) {
    set_last_error(ERROR_NOT_SUPPORTED);
    RET(0);
}

// no device handles are given out
void I_kernel32_dll_DeviceIoControl(CPU *c) {
    set_last_error(ERROR_INVALID_HANDLE);
    RET(0);
}

void I_advapi32_dll_LookupPrivilegeValueA(CPU *c) {
    set_last_error(ERROR_NO_SUCH_PRIVILEGE);
    RET(0);
}

void I_advapi32_dll_ImpersonateSelf(CPU *c) {
    set_last_error(ERROR_ACCESS_DENIED);
    RET(0);
}

// ---------------- user32, gdi32, setupapi ----------------
#define KEYBOARD_LAYOUT_US 0x04090409   // as GetKeyboardLayout (user32.c)
void I_user32_dll_LoadKeyboardLayoutA(CPU *c) {
    RET(KEYBOARD_LAYOUT_US);
}

void I_user32_dll_SetProcessDpiAwarenessContext(CPU *c) {
    RET(1);
}

// returns the thread's previous context
#define DPI_AWARENESS_CONTEXT_UNAWARE (-1ll)
void I_user32_dll_SetThreadDpiAwarenessContext(CPU *c) {
    static __thread int64_t context = DPI_AWARENESS_CONTEXT_UNAWARE;
    int64_t previous = context;
    context = (int64_t)A0;
    RET(previous);
}

// GDI draws nothing here: the text is accepted
void I_gdi32_dll_ExtTextOutA(CPU *c) {
    RET(1);
}

void I_setupapi_dll_SetupDiGetDeviceInstanceIdW(CPU *c) {
    set_last_error(ERROR_INVALID_HANDLE);
    RET(0);
}

// ---------------- COM helpers ----------------
void I_ole32_dll_CoCreateGuid(CPU *c);
void I_rpcrt4_dll_UuidCreate(CPU *c) {
    I_ole32_dll_CoCreateGuid(c);
}

// oleaut32 #8 VariantInit, #9 VariantClear: the runtime hands out no BSTRs or interfaces in VARIANTs, so there is
// nothing to free
#define VARIANT_SIZE 24
void I_oleaut32_dll__8(CPU *c) {
    memset(PTR(A0), 0, VARIANT_SIZE);
}

void I_oleaut32_dll__9(CPU *c) {
    memset(PTR(A0), 0, VARIANT_SIZE);
    RET(0);
}

// ---------------- C runtime ----------------
CRT(string, strcoll) {
    int order = strcmp(PTR(A0), PTR(A1));
    RET((uint32_t)(order < 0 ? -1 : order > 0));
}

// strtok(string, delimiters): the position is kept per thread
CRT(string, strtok) {
    static __thread char *position;
    char *token = strtok_r(PTR(A0), PTR(A1), &position);
    RET(G(token));
}

static int in_set16(uint16_t unit, const uint16_t *set) {
    while (*set && *set != unit)
        set++;
    return *set != 0;
}

// wcstok(string, delimiters, *context); a NULL context: the position is kept per thread
CRT(string, wcstok) {
    static __thread uint64_t thread_position;
    uint64_t position_address = A2 ? A2 : G(&thread_position);
    const uint16_t *delimiters = PTR(A1);
    uint16_t *cursor = A0 ? PTR(A0) : PTR(rd64(position_address));
    if (!cursor) {
        RET(0);
        return;
    }
    while (*cursor && in_set16(*cursor, delimiters))
        cursor++;
    uint16_t *token = cursor;
    while (*cursor && !in_set16(*cursor, delimiters))
        cursor++;
    if (*cursor)
        *cursor++ = 0;
    wr64(position_address, G(cursor));
    RET(token == cursor ? 0 : G(token));
}

// the code page has single-byte characters
CRT(multibyte, _mbschr) {
    char *found = strchr(PTR(A0), (int)(uint8_t)A1);
    RET(G(found));
}

CRT(multibyte, _mbsnbcpy) {
    strncpy(PTR(A0), PTR(A1), A2);
    RET(A0);
}

// _itoa(value, buffer, radix): only base 10 shows a sign
CRT(convert, _itoa) {
    int32_t value = (int32_t)A0;
    uint32_t radix = (uint32_t)A2;
    char *buffer = PTR(A1);
    int negative = radix == 10 && value < 0;
    uint32_t rest = negative ? 0u - (uint32_t)value : (uint32_t)value;
    char digits[33];
    int count = 0;
    if (radix < 2 || radix > 36) {
        *buffer = 0;
        ucrt_set_errno(EINVAL);
        RET(A1);
        return;
    }
    do {
        digits[count++] = "0123456789abcdefghijklmnopqrstuvwxyz"[rest % radix];
        rest /= radix;
    } while (rest);
    if (negative)
        *buffer++ = '-';
    while (count)
        *buffer++ = digits[--count];
    *buffer = 0;
    RET(A1);
}

CRT(math, cbrtf) {
    RETF(cbrtf(AF(0)));
}

void I_api_ms_win_crt_math_l1_1_0_dll__fdclass(CPU *c);
// _fdtest(const float *): _fdclass of what it points at
CRT(math, _fdtest) {
    memcpy(&c->xmm[0].f[0], PTR(A0), sizeof(float));
    I_api_ms_win_crt_math_l1_1_0_dll__fdclass(c);
}

// _controlfp(new, mask): the value it would have on Windows x64. Translated code always rounds to nearest with
// exceptions masked and keeps denormals, so a request for anything else is only remembered, and noted once.
#define CONTROLFP_DEFAULT 0x0009001Fu   // exceptions masked, round to nearest, 53 bits, denormals kept
#define CONTROLFP_EXCEPTIONS 0x0008001Fu
CRT(runtime, _controlfp) {
    static __thread uint32_t control = CONTROLFP_DEFAULT;
    static _Atomic int noted;
    uint32_t mask = (uint32_t)A1;
    control = (control & ~mask) | ((uint32_t)A0 & mask);
    if ((control & ~CONTROLFP_EXCEPTIONS) != (CONTROLFP_DEFAULT & ~CONTROLFP_EXCEPTIONS) && !noted++)
        rt_log("[ucrt] _controlfp(0x%x, 0x%x): kept, not applied\n", (uint32_t)A0, mask);
    RET(control);
}

CRT(runtime, _crt_at_quick_exit) {
    RET(0);
}

CRT(runtime, _set_abort_behavior) {
    static uint32_t behavior = 3;   // _WRITE_ABORT_MSG | _CALL_REPORTFAULT
    uint32_t previous = behavior;
    behavior = (behavior & ~(uint32_t)A1) | ((uint32_t)A0 & (uint32_t)A1);
    RET(previous);
}

// The handlers are only handed back: terminate() logs and aborts (ucrt.c).
CRT(runtime, set_terminate) {
    static __thread uint64_t handler;
    uint64_t previous = handler;
    handler = A0;
    RET(previous);
}

void I_vcruntime140_dll_set_unexpected(CPU *c) {
    static __thread uint64_t handler;
    uint64_t previous = handler;
    handler = A0;
    RET(previous);
}

// ---------------- msvcp140: std::_MP_* (the 64-bit generators of <random>) ----------------
// A number is five digits of 32 bits, each in a uint64_t, the lowest first.
#define MP_DIGITS 5
#define MP_DIGIT_MASK 0xFFFFFFFFull

// _MP_Add(number, value)
void I_msvcp140_dll___MP_Add_std__YAXQEA_K_K_Z(CPU *c) {
    uint64_t *digits = PTR(A0);
    uint64_t addend[MP_DIGITS] = { A1 & MP_DIGIT_MASK, A1 >> 32 };
    uint64_t carry = 0;
    for (int i = 0; i < MP_DIGITS; i++) {
        uint64_t sum = digits[i] + addend[i] + carry;
        digits[i] = sum & MP_DIGIT_MASK;
        carry = sum >> 32;
    }
}

// _MP_Get(number): its low 64 bits
void I_msvcp140_dll___MP_Get_std__YA_KQEA_K_Z(CPU *c) {
    const uint64_t *digits = PTR(A0);
    RET((digits[1] << 32) + digits[0]);
}

// _MP_Mul(number, a, b): number = a * b
void I_msvcp140_dll___MP_Mul_std__YAXQEA_K_K1_Z(CPU *c) {
    uint64_t *digits = PTR(A0);
    unsigned __int128 product = (unsigned __int128)A1 * A2;
    for (int i = 0; i < MP_DIGITS; i++) {
        digits[i] = (uint64_t)product & MP_DIGIT_MASK;
        product >>= 32;
    }
}

// _MP_Rem(number, divisor): number %= divisor
void I_msvcp140_dll___MP_Rem_std__YAXQEA_K_K_Z(CPU *c) {
    uint64_t *digits = PTR(A0);
    unsigned __int128 remainder = 0;
    for (int i = MP_DIGITS - 1; i >= 0; i--) {
        remainder = (remainder << 32 | digits[i]) % A1;
        digits[i] = 0;
    }
    digits[0] = (uint64_t)remainder & MP_DIGIT_MASK;
    digits[1] = (uint64_t)remainder >> 32;
}
