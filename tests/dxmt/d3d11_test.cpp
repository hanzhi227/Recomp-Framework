// A native Direct3D 11 program on DXMT, without a window: it draws into a texture and reads the result back, and runs
// small compute shaders, whose translation by the airconv tool (the program's argument) it also checks.
// It shows that the libraries dxmt/dxmt.mk builds work on this Mac. bridge_test.c is the one that calls them as a
// recompiled game does.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>
#include <unistd.h>
#include <d3d11.h>
#include "d3d12tokenizedprogramformat.hpp"

static const UINT SIDE = 64;

static int failed(const char *what, HRESULT result) {
    if (SUCCEEDED(result))
        return 0;
    printf("FAILED %s: 0x%08x\n", what, (unsigned)result);
    return 1;
}

// One pixel of a mapped RGBA8 texture.
static const unsigned char *pixel_at(const D3D11_MAPPED_SUBRESOURCE &mapped, UINT x, UINT y) {
    return (const unsigned char *)mapped.pData + y * mapped.RowPitch + x * 4;
}

static int check_pixel(const char *what, const unsigned char *pixel, int red, int green, int blue) {
    // a colour of 0.5 may round to 127 or 128
    int right = abs(pixel[0] - red) <= 1 && abs(pixel[1] - green) <= 1 && abs(pixel[2] - blue) <= 1;
    printf("%s %s: %u %u %u %u\n", right ? "ok    " : "FAILED", what, pixel[0], pixel[1], pixel[2], pixel[3]);
    return right ? 0 : 1;
}

// Only Microsoft's fxc compiles HLSL to DXBC, the shaders Direct3D 11 takes (dxc, which a Mac has with the Vulkan SDK,
// produces DXIL). So the shaders here are assembled by hand, token by token. What this doesn't test: drawing with them.

using namespace microsoft;
typedef std::vector<uint32_t> Tokens;

static uint32_t operand_token(uint32_t type, uint32_t components, uint32_t dimensions) {
    return ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(components) | ENCODE_D3D10_SB_OPERAND_TYPE(type) |
           ENCODE_D3D10_SB_OPERAND_INDEX_DIMENSION(dimensions);
}

// All four components of register `index`, written or read: the mask or the swizzle is xyzw.
static Tokens written(uint32_t type, uint32_t index) {
    uint32_t mask = ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE) |
                    D3D10_SB_OPERAND_4_COMPONENT_MASK_ALL;
    return { operand_token(type, D3D10_SB_OPERAND_4_COMPONENT, D3D10_SB_OPERAND_INDEX_1D) | mask, index };
}

static Tokens read(uint32_t type, uint32_t index) {
    uint32_t swizzle = ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MODE) |
                       D3D10_SB_OPERAND_4_COMPONENT_NOSWIZZLE;
    return { operand_token(type, D3D10_SB_OPERAND_4_COMPONENT, D3D10_SB_OPERAND_INDEX_1D) | swizzle, index };
}

static Tokens constant(uint32_t x) {
    return { operand_token(D3D10_SB_OPERAND_TYPE_IMMEDIATE32, D3D10_SB_OPERAND_1_COMPONENT, D3D10_SB_OPERAND_INDEX_0D),
             x };
}

// The coordinate of texel (x, 0)
static Tokens texel(uint32_t x) {
    return { operand_token(D3D10_SB_OPERAND_TYPE_IMMEDIATE32, D3D10_SB_OPERAND_4_COMPONENT, D3D10_SB_OPERAND_INDEX_0D),
             x, 0, 0, 0 };
}

static const uint32_t TEMP = D3D10_SB_OPERAND_TYPE_TEMP;
static const uint32_t UAV = D3D11_SB_OPERAND_TYPE_UNORDERED_ACCESS_VIEW;
static const uint32_t IF_NOT_ZERO = ENCODE_D3D10_SB_INSTRUCTION_TEST_BOOLEAN(D3D10_SB_INSTRUCTION_TEST_NONZERO);

static Tokens instruction(uint32_t opcode, std::initializer_list<Tokens> operands = {}, uint32_t controls = 0) {
    Tokens tokens = { 0 };
    for (const Tokens &operand : operands)
        tokens.insert(tokens.end(), operand.begin(), operand.end());
    tokens[0] = ENCODE_D3D10_SB_OPCODE_TYPE(opcode) | controls |
                ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH((uint32_t)tokens.size());
    return tokens;
}

static Tokens load(uint32_t temp, uint32_t uav, uint32_t x) {
    return instruction(D3D11_SB_OPCODE_LD_UAV_TYPED, { written(TEMP, temp), texel(x), read(UAV, uav) });
}

static Tokens store(uint32_t uav, uint32_t x, uint32_t temp) {
    return instruction(D3D11_SB_OPCODE_STORE_UAV_TYPED, { written(UAV, uav), texel(x), read(TEMP, temp) });
}

static Tokens add(uint32_t temp, uint32_t value) {
    return instruction(D3D10_SB_OPCODE_IADD, { written(TEMP, temp), read(TEMP, temp), constant(value) });
}

static Tokens set(uint32_t temp, uint32_t value) {
    return instruction(D3D10_SB_OPCODE_MOV, { written(TEMP, temp), constant(value) });
}

// `body` eight times. The counter is r7 and the test r6.
static std::vector<Tokens> eight_times(std::vector<Tokens> body) {
    std::vector<Tokens> code = {
        set(7, 0),
        instruction(D3D10_SB_OPCODE_LOOP),
        instruction(D3D10_SB_OPCODE_UGE, { written(TEMP, 6), read(TEMP, 7), constant(8) }),
        instruction(D3D10_SB_OPCODE_BREAKC, { read(TEMP, 6) }, IF_NOT_ZERO),
    };
    code.insert(code.end(), body.begin(), body.end());
    code.push_back(add(7, 1));
    code.push_back(instruction(D3D10_SB_OPCODE_ENDLOOP));
    return code;
}

static const uint32_t TOKEN_SIZE = sizeof(uint32_t);

// A DXBC file with empty signatures: a shader with one RWTexture2D<uint> (u0, with `flags`) or two (u0 and u1). As in
// fxc's output, there must be none that the code doesn't use.
static Tokens shader_file(uint32_t program_type, uint32_t textures, const std::vector<Tokens> &code,
                          uint32_t flags = 0) {
    Tokens program = { ENCODE_D3D10_SB_TOKENIZED_PROGRAM_VERSION_TOKEN(program_type, 5, 0), 0 };
    auto append = [&program](const Tokens &tokens) { program.insert(program.end(), tokens.begin(), tokens.end()); };
    const uint32_t uint_texels = 0x4444;   // D3D10_SB_RETURN_TYPE_UINT for each component
    for (uint32_t slot = 0; slot < textures; slot++) {
        uint32_t controls = ENCODE_D3D10_SB_RESOURCE_DIMENSION(D3D10_SB_RESOURCE_DIMENSION_TEXTURE2D);
        if (slot == 0)
            controls |= flags;
        append(instruction(D3D11_SB_OPCODE_DCL_UNORDERED_ACCESS_VIEW_TYPED,
                           { { operand_token(UAV, D3D10_SB_OPERAND_0_COMPONENT, D3D10_SB_OPERAND_INDEX_1D), slot },
                             { uint_texels } }, controls));
    }
    append(instruction(D3D10_SB_OPCODE_DCL_TEMPS, { { 8 } }));
    if (program_type == D3D11_SB_COMPUTE_SHADER)
        append(instruction(D3D11_SB_OPCODE_DCL_THREAD_GROUP, { { 1, 1, 1 } }));
    for (const Tokens &tokens : code)
        append(tokens);
    append(instruction(D3D10_SB_OPCODE_RET));
    program[1] = (uint32_t)program.size();

    // the header: a hash, which DXMT doesn't check, the version, the file's size, then where the three chunks start
    uint32_t header_size = 11 * TOKEN_SIZE;
    uint32_t signature_size = 4 * TOKEN_SIZE;
    uint32_t program_size = (uint32_t)program.size() * TOKEN_SIZE;
    uint32_t program_start = header_size + 2 * signature_size;
    Tokens file = { 'D' | 'X' << 8 | 'B' << 16 | 'C' << 24, 0, 0, 0, 0, 1, program_start + 2 * TOKEN_SIZE + program_size, 3,
                    header_size, header_size + signature_size, program_start };
    Tokens input = { 'I' | 'S' << 8 | 'G' << 16 | 'N' << 24, 2 * TOKEN_SIZE, 0, 2 * TOKEN_SIZE };
    Tokens output = { 'O' | 'S' << 8 | 'G' << 16 | 'N' << 24, 2 * TOKEN_SIZE, 0, 2 * TOKEN_SIZE };
    Tokens program_chunk = { 'S' | 'H' << 8 | 'E' << 16 | 'X' << 24, program_size };
    for (const Tokens &tokens : { input, output, program_chunk, program })
        file.insert(file.end(), tokens.begin(), tokens.end());
    return file;
}

// How many texture fences the translated shader calls, or -1.
static int count_fences(const std::string &airconv, const Tokens &shader) {
    char path[] = "/tmp/d3d11_test.XXXXXX";
    int descriptor = mkstemp(path);
    if (descriptor < 0)
        return -1;
    FILE *file = fdopen(descriptor, "wb");
    fwrite(shader.data(), TOKEN_SIZE, shader.size(), file);
    fclose(file);

    FILE *output = popen(("'" + airconv + "' -S -o - " + path).c_str(), "r");
    int fences = 0;
    char line[4096];
    while (output && fgets(line, sizeof line, output))
        fences += strstr(line, "call void @air.fence_texture") != nullptr;
    int status = output ? pclose(output) : -1;
    unlink(path);
    return status == 0 ? fences : -1;
}

struct FenceTest {
    const char *what;
    Tokens shader;
    int fences;             // how many must be left
    UINT dispatches;        // 0: only the translation is checked
    uint32_t expected;      // texel (0, 0) of u0 at the end; it starts as 0
};

static std::vector<FenceTest> fence_tests() {
    const uint32_t CS = D3D11_SB_COMPUTE_SHADER;
    std::vector<Tokens> increment = { load(0, 0, 0), add(0, 1), store(0, 0, 0) };
    // u0 is written as well, at a texel that doesn't matter: only then is it read-write in Metal
    std::vector<Tokens> through_other_binding = eight_times({ load(0, 0, 0), add(0, 1), store(1, 0, 0) });
    through_other_binding.push_back(store(0, 1, 0));
    std::vector<Tokens> write_first = { set(1, 5), store(1, 0, 1), load(0, 0, 0), add(0, 1), store(0, 0, 0) };
    std::vector<Tokens> atomic_first = {
        instruction(D3D11_SB_OPCODE_ATOMIC_IADD, { written(UAV, 1), texel(0), constant(5) }),
        load(0, 0, 0), add(0, 1), store(0, 0, 0),
    };
    // if (u1[0]) u0[0] = 9; else u0[0] = u0[0] + 1;
    std::vector<Tokens> other_branch = {
        load(1, 1, 0),
        instruction(D3D10_SB_OPCODE_IF, { read(TEMP, 1) }, IF_NOT_ZERO), set(0, 9), store(0, 0, 0),
        instruction(D3D10_SB_OPCODE_ELSE), load(0, 0, 0), add(0, 1), store(0, 0, 0),
        instruction(D3D10_SB_OPCODE_ENDIF),
    };
    // if (u1[0]) u1[0] = 9; u0[0] = u0[0] + 1;
    std::vector<Tokens> maybe_written = {
        load(1, 1, 0),
        instruction(D3D10_SB_OPCODE_IF, { read(TEMP, 1) }, IF_NOT_ZERO), set(0, 9), store(1, 0, 0),
        instruction(D3D10_SB_OPCODE_ENDIF),
        load(0, 0, 0), add(0, 1), store(0, 0, 0),
    };
    // "Another binding" may be the same texture. Direct3D 11 refuses to bind one texture twice, so those don't run.
    return {
        { "read, then write", shader_file(CS, 1, increment), 0, 3, 3 },
        { "write in the last turn of a loop", shader_file(CS, 1, eight_times(increment)), 1, 1, 8 },
        { "the same through another binding", shader_file(CS, 2, through_other_binding), 1, 0, 0 },
        { "write through another binding", shader_file(CS, 2, write_first), 1, 0, 0 },
        { "atomic through another binding", shader_file(CS, 2, atomic_first), 1, 0, 0 },
        { "write in the other branch", shader_file(CS, 2, other_branch), 0, 3, 3 },
        { "write in a branch before", shader_file(CS, 2, maybe_written), 1, 3, 3 },
        { "globally coherent", shader_file(CS, 1, increment, D3D11_SB_GLOBALLY_COHERENT_ACCESS), 1, 3, 3 },
        { "pixel shader", shader_file(D3D10_SB_PIXEL_SHADER, 1, increment), 1, 0, 0 },
    };
}

// Runs the test's shader on cleared textures. Returns texel (0, 0) of u0.
static uint32_t run_shader(ID3D11Device *device, ID3D11DeviceContext *context, const FenceTest &test) {
    ID3D11ComputeShader *shader = nullptr;
    if (failed("CreateComputeShader", device->CreateComputeShader(test.shader.data(), test.shader.size() * TOKEN_SIZE,
                                                                 nullptr, &shader)))
        exit(1);
    D3D11_TEXTURE2D_DESC description = {};
    description.Width = 4;
    description.Height = 4;
    description.MipLevels = 1;
    description.ArraySize = 1;
    description.Format = DXGI_FORMAT_R32_UINT;
    description.SampleDesc.Count = 1;
    description.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    ID3D11Texture2D *textures[2] = {};
    ID3D11UnorderedAccessView *views[2] = {};
    for (int slot = 0; slot < 2; slot++) {
        if (failed("CreateTexture2D (uint)", device->CreateTexture2D(&description, nullptr, &textures[slot])))
            exit(1);
        if (failed("CreateUnorderedAccessView",
                   device->CreateUnorderedAccessView(textures[slot], nullptr, &views[slot])))
            exit(1);
        const UINT zero[4] = {};
        context->ClearUnorderedAccessViewUint(views[slot], zero);
    }
    description.Usage = D3D11_USAGE_STAGING;
    description.BindFlags = 0;
    description.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *staging = nullptr;
    if (failed("CreateTexture2D (uint, staging)", device->CreateTexture2D(&description, nullptr, &staging)))
        exit(1);

    context->CSSetShader(shader, nullptr, 0);
    context->CSSetUnorderedAccessViews(0, 2, views, nullptr);
    for (UINT i = 0; i < test.dispatches; i++)
        context->Dispatch(1, 1, 1);
    ID3D11UnorderedAccessView *none[2] = {};
    context->CSSetUnorderedAccessViews(0, 2, none, nullptr);
    context->CopyResource(staging, textures[0]);
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    if (failed("Map (uint)", context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped)))
        exit(1);
    uint32_t value = *(const uint32_t *)mapped.pData;
    context->Unmap(staging, 0);

    staging->Release();
    for (int slot = 0; slot < 2; slot++) {
        views[slot]->Release();
        textures[slot]->Release();
    }
    shader->Release();
    return value;
}

// A load from a read-write texture needs a fence when the shader may have written a texture before it, and in a compute
// shader only then.
static int check_fences(ID3D11Device *device, ID3D11DeviceContext *context, const std::string &airconv) {
    int problems = 0;
    for (const FenceTest &test : fence_tests()) {
        int fences = count_fences(airconv, test.shader);
        uint32_t value = test.dispatches ? run_shader(device, context, test) : 0;
        bool right = fences == test.fences && value == test.expected;
        printf("%s %s: %d fences, result %u\n", right ? "ok    " : "FAILED", test.what, fences, value);
        problems += !right;
    }
    return problems;
}

int main(int argc, char **argv) {
    if (argc != 2) {
        printf("usage: d3d11_test <airconv>\n");
        return 1;
    }
    ID3D11Device *device = nullptr;
    ID3D11DeviceContext *context = nullptr;
    D3D_FEATURE_LEVEL level = (D3D_FEATURE_LEVEL)0;
    HRESULT result = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                       &device, &level, &context);
    if (failed("D3D11CreateDevice", result))
        return 1;
    printf("ok     device, feature level 0x%x\n", (unsigned)level);

    D3D11_TEXTURE2D_DESC description = {};
    description.Width = SIDE;
    description.Height = SIDE;
    description.MipLevels = 1;
    description.ArraySize = 1;
    description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    description.SampleDesc.Count = 1;
    description.Usage = D3D11_USAGE_DEFAULT;
    description.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D *target = nullptr;
    if (failed("CreateTexture2D (render target)", device->CreateTexture2D(&description, nullptr, &target)))
        return 1;
    ID3D11RenderTargetView *view = nullptr;
    if (failed("CreateRenderTargetView", device->CreateRenderTargetView(target, nullptr, &view)))
        return 1;

    description.Usage = D3D11_USAGE_STAGING;
    description.BindFlags = 0;
    description.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *staging = nullptr;
    if (failed("CreateTexture2D (staging)", device->CreateTexture2D(&description, nullptr, &staging)))
        return 1;

    const float orange[4] = { 1.0f, 0.5f, 0.0f, 1.0f };
    context->ClearRenderTargetView(view, orange);
    context->CopyResource(staging, target);

    D3D11_MAPPED_SUBRESOURCE mapped = {};
    if (failed("Map", context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped)))
        return 1;
    int problems = check_pixel("cleared pixel", pixel_at(mapped, SIDE / 2, SIDE / 2), 255, 128, 0);
    context->Unmap(staging, 0);
    problems += check_fences(device, context, argv[1]);

    staging->Release();
    view->Release();
    target->Release();
    context->Release();
    device->Release();
    printf(problems ? "FAILED\n" : "all ok\n");
    return problems ? 1 : 0;
}
