// version.dll's ANSI functions: the version resource of an .exe or .dll, read from the file on the host. God of War
// reads its own build number this way and doesn't start without it. The wide functions (win32_more.c, apiset.c)
// still report that files have no version resource, which the games that call them were ported with.
#include "rt.h"
#include <string.h>
#include <strings.h>

#define ERROR_FILE_NOT_FOUND 2
#define ERROR_RESOURCE_TYPE_NOT_FOUND 1813

typedef struct {
    uint8_t *bytes;
    size_t size;
} File;

static File read_file(const char *host_path) {
    File file = { NULL, 0 };
    FILE *stream = host_path ? fopen(host_path, "rb") : NULL;
    if (!stream)
        return file;
    fseeko(stream, 0, SEEK_END);
    off_t size = ftello(stream);
    rewind(stream);
    file.bytes = size > 0 ? malloc((size_t)size) : NULL;
    if (file.bytes && fread(file.bytes, 1, (size_t)size, stream) == (size_t)size)
        file.size = (size_t)size;
    fclose(stream);
    return file;
}

// little-endian reads that give 0 past the end of the file
static uint16_t file16(const File *file, size_t offset) {
    if (offset > file->size || file->size - offset < 2)
        return 0;
    return (uint16_t)(file->bytes[offset] | file->bytes[offset + 1] << 8);
}
static uint32_t file32(const File *file, size_t offset) {
    return file16(file, offset) | (uint32_t)file16(file, offset + 2) << 16;
}

// ---------------- finding the resource in the file ----------------
#define PE_HEADER_OFFSET 0x3C
#define PE_SIGNATURE 0x4550
#define PE_SECTION_COUNT 6
#define PE_OPTIONAL_SIZE 20
#define PE_OPTIONAL 24
#define PE32_PLUS 0x20B
#define PE32_DIRECTORIES 96
#define PE32_PLUS_DIRECTORIES 112
#define RESOURCE_DIRECTORY 2   // its index among the data directories
#define SECTION_SIZE 40
#define SECTION_RVA 12
#define SECTION_RAW_SIZE 16
#define SECTION_RAW_OFFSET 20
#define RT_VERSION 16

static size_t rva_to_offset(const File *file, uint32_t rva) {
    size_t pe = file32(file, PE_HEADER_OFFSET);
    size_t section = pe + PE_OPTIONAL + file16(file, pe + PE_OPTIONAL_SIZE);
    for (int i = 0; i < file16(file, pe + PE_SECTION_COUNT); i++, section += SECTION_SIZE) {
        uint32_t start = file32(file, section + SECTION_RVA);
        if (rva >= start && rva - start < file32(file, section + SECTION_RAW_SIZE))
            return (size_t)file32(file, section + SECTION_RAW_OFFSET) + (rva - start);
    }
    return 0;
}

// The entry with this ID in a resource directory, or its first entry (id -1): the offset it holds, from the start of
// the resources. 0: there is none.
#define RESOURCE_NAMED_COUNT 12
#define RESOURCE_ID_COUNT 14
#define RESOURCE_ENTRIES 16
#define RESOURCE_SUBDIRECTORY 0x80000000u
static uint32_t resource_entry(const File *file, size_t directory, int id) {
    int count = file16(file, directory + RESOURCE_NAMED_COUNT) + file16(file, directory + RESOURCE_ID_COUNT);
    for (int i = 0; i < count; i++) {
        size_t entry = directory + RESOURCE_ENTRIES + 8 * (size_t)i;
        if (id < 0 || file32(file, entry) == (uint32_t)id)
            return file32(file, entry + 4) & ~RESOURCE_SUBDIRECTORY;
    }
    return 0;
}

// the file offset and size of the version resource; 0 when the file has none
static size_t find_version(const File *file, uint32_t *size) {
    size_t pe = file32(file, PE_HEADER_OFFSET);
    if (file32(file, pe) != PE_SIGNATURE)
        return 0;
    size_t directories =
        pe + PE_OPTIONAL + (file16(file, pe + PE_OPTIONAL) == PE32_PLUS ? PE32_PLUS_DIRECTORIES : PE32_DIRECTORIES);
    size_t resources = rva_to_offset(file, file32(file, directories + 8 * RESOURCE_DIRECTORY));
    uint32_t type = resources ? resource_entry(file, resources, RT_VERSION) : 0;
    uint32_t name = type ? resource_entry(file, resources + type, -1) : 0;
    uint32_t language = name ? resource_entry(file, resources + name, -1) : 0;
    if (!language)
        return 0;
    size_t offset = rva_to_offset(file, file32(file, resources + language));
    *size = file32(file, resources + language + 4);
    if (!offset || offset > file->size || file->size - offset < *size)
        return 0;
    return offset;
}

// GetFileVersionInfoSizeA(file name, *handle)
void I_version_dll_GetFileVersionInfoSizeA(CPU *c) {
    char *host_path = A0 ? rt_host_path(PTR(A0)) : NULL;
    File file = read_file(host_path);
    uint32_t size = 0;
    if (A1)
        wr32(A1, 0);
    if (!find_version(&file, &size)) {
        size = 0;
        set_last_error(file.size ? ERROR_RESOURCE_TYPE_NOT_FOUND : ERROR_FILE_NOT_FOUND);
    }
    free(file.bytes);
    free(host_path);
    RET(size);
}

// GetFileVersionInfoA(file name, handle, size, buffer): never expose a root length larger than the buffer
void I_version_dll_GetFileVersionInfoA(CPU *c) {
    char *host_path = A0 ? rt_host_path(PTR(A0)) : NULL;
    File file = read_file(host_path);
    uint32_t size = 0;
    size_t offset = find_version(&file, &size);
    if (offset && (!A3 || (uint32_t)A2 < size)) {
        set_last_error(122);   // ERROR_INSUFFICIENT_BUFFER
        offset = 0;
    } else if (offset) {
        uint32_t capacity = (uint32_t)A2;
        memset(PTR(A3), 0, capacity);
        memcpy(PTR(A3), file.bytes + offset, size);
    } else {
        set_last_error(file.size ? ERROR_RESOURCE_TYPE_NOT_FOUND : ERROR_FILE_NOT_FOUND);
    }
    free(file.bytes);
    free(host_path);
    RET(offset != 0);
}

// ---------------- reading values out of the resource ----------------
// The resource is a tree of blocks: length, value length, type (1: text, whose value length counts characters), the
// name in UTF-16, the value and the child blocks, the last two each on a 4-byte boundary of the resource.
typedef struct {
    size_t end;
    size_t name;
    size_t value;
    size_t children;
    uint16_t value_length;
    uint16_t is_text;
} Block;

static size_t align4(size_t offset) {
    return (offset + 3) & ~(size_t)3;
}

static int read_block(const File *resource, size_t start, Block *block) {
    uint16_t length = file16(resource, start);
    if (length < 8 || start > resource->size || length > resource->size - start)
        return 0;
    block->end = start + length;
    block->value_length = file16(resource, start + 2);
    block->is_text = file16(resource, start + 4);
    block->name = start + 6;
    size_t cursor = block->name;
    while (cursor < block->end && file16(resource, cursor))
        cursor += 2;
    block->value = align4(cursor + 2);
    size_t value_end = block->value + (size_t)block->value_length * (block->is_text ? 2 : 1);
    block->children = align4(value_end);
    if (value_end > block->end)
        return 0;
    return !block->is_text || !block->value_length || !file16(resource, value_end - 2);
}

static int block_named(const File *resource, const Block *block, const char *name, size_t length) {
    for (size_t i = 0; i < length; i++) {
        uint16_t unit = file16(resource, block->name + 2 * i);
        if (!unit || unit > 0x7F || strncasecmp(&(char){ (char)unit }, name + i, 1))
            return 0;
    }
    return !file16(resource, block->name + 2 * length);
}

// VerQueryValueA(resource, path, *value, *length). "\" is VS_FIXEDFILEINFO; otherwise the path names a block at each
// level, such as \StringFileInfo\040904b0\ProductName.
void I_version_dll_VerQueryValueA(CPU *c) {
    uint64_t value_pointer = A2;
    uint64_t length_pointer = A3;
    File resource = { PTR(A0), A0 ? rd16(A0) : 0 };
    const char *path = PTR(A1);
    Block block;
    int found = path && value_pointer && read_block(&resource, 0, &block);
    while (found && *path) {
        path += strspn(path, "\\");
        size_t length = strcspn(path, "\\");
        if (!length)
            break;
        size_t child = block.children;
        size_t end = block.end;
        found = 0;
        while (!found && child < end && read_block(&resource, child, &block)) {
            if (block.end > end)
                break;
            found = block_named(&resource, &block, path, length);
            child = align4(block.end);
        }
        path += length;
    }
    if (!found) {
        set_last_error(ERROR_RESOURCE_TYPE_NOT_FOUND);
        RET(0);
        return;
    }
    if (block.is_text && block.value_length) {
        // the ANSI form has to outlive the call; a game asks for a few strings once, so the copy is never freed
        char *text = w16_to_utf8((const uint16_t *)(resource.bytes + block.value));
        wr64(value_pointer, G(text));
        if (length_pointer)
            wr32(length_pointer, (uint32_t)strlen(text) + 1);
    } else {
        wr64(value_pointer, A0 + block.value);
        if (length_pointer)
            wr32(length_pointer, block.value_length);
    }
    RET(1);
}
