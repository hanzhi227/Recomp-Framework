// The record of used pipelines (d3d11.pipelinePrewarm): first the file by itself, which has to survive whatever happens
// to it, then what it is for. Sessions that each run in their own process draw with pipelines they haven't used before,
// and report how long the command stream waited for them (d3d11.pipelineTiming).
//   pipeline_record_test <empty folder>
#include "DXBCParser/d3d12tokenizedprogramformat.hpp"
#include "dxmt_pipeline_record.hpp"
#include <CoreFoundation/CoreFoundation.h>
#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <d3d11.h>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using dxmt::PipelineRecordFile;
using dxmt::Sha1Digest;
using dxmt::Sha1HashState;
using namespace microsoft;   // the tokens of DXBC
using Records = std::vector<std::string>;
namespace fs = std::filesystem;

static int failures = 0;

static void check(bool right, const std::string &what) {
    printf("%s %s\n", right ? "ok    " : "FAILED", what.c_str());
    fflush(stdout);
    failures += !right;
}

// ---------------- the file ----------------

static const Sha1Digest THIS_GPU = Sha1HashState::compute("this", 4);
static const Sha1Digest OTHER_GPU = Sha1HashState::compute("other", 5);

static std::string read_file(const fs::path &path) {
    std::ifstream file(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(file), {});
}

static void write_file(const fs::path &path, const std::string &content) {
    std::ofstream(path, std::ios::binary) << content;
}

// The header: "DXMTPIPE", what the records are for, and the digest of the records
static const size_t DIGEST_OFFSET = 8 + sizeof(Sha1Digest);
static const size_t HEADER_SIZE = DIGEST_OFFSET + sizeof(Sha1Digest);

// `file` with other records, and a header that is right for them.
static std::string signed_file(const std::string &file, const std::string &records) {
    Sha1Digest digest = Sha1HashState::compute(records.data(), records.size());
    return file.substr(0, DIGEST_OFFSET) + std::string((const char *)digest.data, sizeof(digest.data)) + records;
}

// Keeps which shaders each record is for, and makes everything after them values that Direct3D doesn't have.
static std::string with_impossible_values(const std::string &file) {
    const size_t SHADERS_END = sizeof(uint32_t) + 6 * sizeof(Sha1Digest);
    std::string records = file.substr(HEADER_SIZE);
    for (size_t begin = 0; begin < records.size();) {
        uint32_t size;
        memcpy(&size, &records[begin], sizeof(size));
        begin += sizeof(size);
        std::fill(records.begin() + begin + SHADERS_END, records.begin() + begin + size, '\xff');
        begin += size;
    }
    return signed_file(file, records);
}

static void test_round_trip(const fs::path &path) {
    PipelineRecordFile file(path, THIS_GPU);
    check(file.load().empty(), "no file: no records");
    check(file.save({ "a", "b" }) && file.load() == Records{ "a", "b" }, "records are read back");
    check(file.save({ "c", "a" }) && file.load() == Records{ "c", "a", "b" }, "used ones first, earlier ones kept");
    check(!PipelineRecordFile("", THIS_GPU).save({ "a" }), "no path: nothing is saved");
    check(!PipelineRecordFile(path / "missing/file", THIS_GPU).save({ "a" }), "no folder: nothing is saved");
}

static void test_damage(const fs::path &path) {
    PipelineRecordFile file(path, THIS_GPU);
    file.save({ "first record", "second record" });
    const std::string good = read_file(path);

    bool all_ignored = true;
    for (size_t length = 0; length < good.size(); length++) {
        write_file(path, good.substr(0, length));
        // without its records the file is a header whose digest is of something else
        all_ignored = all_ignored && file.load().empty();
    }
    check(all_ignored, "cut off at any length: ignored");

    all_ignored = true;
    for (size_t i = 0; i < good.size(); i++) {
        std::string damaged = good;
        damaged[i] ^= 0x10;
        write_file(path, damaged);
        all_ignored = all_ignored && file.load().empty();
    }
    check(all_ignored, "any byte changed: ignored");

    write_file(path, signed_file(good, std::string("\xff\xff\xff\x7f", 4) + "short"));
    check(file.load().empty(), "a record longer than the file: ignored");
    write_file(path, signed_file(good, "abc"));
    check(file.load().empty(), "half a record size: ignored");
    check(file.save({ "new" }) && file.load() == Records{ "new" }, "the next save replaces a damaged file");
}

static void test_other_gpu(const fs::path &path) {
    PipelineRecordFile(path, THIS_GPU).save({ "a" });
    PipelineRecordFile other(path, OTHER_GPU);
    check(other.load().empty(), "another GPU's file: ignored");
    check(other.save({ "b" }) && other.load() == Records{ "b" }, "and replaced");
}

static void test_limit(const fs::path &path) {
    PipelineRecordFile file(path, THIS_GPU);
    Records old;
    for (size_t i = 0; i < PipelineRecordFile::kMaxRecords; i++)
        old.push_back("old " + std::to_string(i));
    file.save(old);
    file.save({ "new", std::string(PipelineRecordFile::kMaxRecordSize + 1, 'x') });
    Records kept = file.load();
    check(kept.size() == PipelineRecordFile::kMaxRecords, "the number of records is limited");
    check(kept.front() == "new" && kept[1] == "old 0" && kept.back() == old[old.size() - 2],
          "the ones unused for the longest are dropped, and a record that is too large");
}

static bool save_when_free(const PipelineRecordFile &file, const Records &used) {
    while (!file.save(used))
        usleep(100);
    return true;
}

static void test_two_processes(const fs::path &path) {
    const int ROUNDS = 200;
    pid_t writers[2];
    for (int writer = 0; writer < 2; writer++) {
        writers[writer] = fork();
        if (writers[writer])
            continue;
        PipelineRecordFile file(path, THIS_GPU);
        for (int i = 0; i < ROUNDS; i++)
            save_when_free(file, { std::to_string(writer) + " " + std::to_string(i) });
        _exit(0);
    }
    for (pid_t writer : writers)
        waitpid(writer, nullptr, 0);
    size_t saved = PipelineRecordFile(path, THIS_GPU).load().size();
    check(saved == 2 * ROUNDS, "two processes saving at once: " + std::to_string(saved) + " of 400 records kept");
}

static void test_killed_while_saving(const fs::path &path) {
    PipelineRecordFile file(path, THIS_GPU);
    const Records records(1, std::string(PipelineRecordFile::kMaxRecordSize, 'r'));
    Records many = records;
    for (int i = 0; i < 2000; i++)
        many.push_back(std::to_string(i) + std::string(1000, 'm'));
    file.save(many);

    int intact = 0;
    const int KILLS = 100;
    for (int i = 0; i < KILLS; i++) {
        pid_t writer = fork();
        if (!writer) {
            for (int round = 0;; round++)
                file.save({ std::to_string(round) });
        }
        usleep(2000 + i * 137);
        kill(writer, SIGKILL);
        waitpid(writer, nullptr, 0);
        intact += file.load().size() >= many.size();
    }
    check(intact == KILLS, "killed while saving: intact " + std::to_string(intact) + " of 100 times");
    check(file.save({ "after" }) && file.load().front() == "after", "and the lock of a killed process is free");
}

static void test_file(const fs::path &folder) {
    int number = 0;
    for (auto test : { test_round_trip, test_damage, test_other_gpu, test_limit, test_two_processes,
                       test_killed_while_saving })
        test(folder / ("record" + std::to_string(number++)));
}

// ---------------- shaders ----------------
// Only Microsoft's compiler makes DXBC, so the shaders are put together here from the tokens of its instructions.

using Tokens = std::vector<uint32_t>;

enum Operand : uint32_t {
    // the register's number follows each of these
    TEMP_MASK = 0x001000f2,      // r#.xyzw, written
    TEMP = 0x00100e46,           // r#.xyzw, read
    INPUT_MASK = 0x001010f2,     // v#.xyzw, declared
    INPUT = 0x00101e46,          // v#.xyzw, read
    OUTPUT_MASK = 0x001020f2,    // o#.xyzw
    UAV = 0x0011e000,            // u#, declared
    UAV_MASK = 0x0011e0f2,       // u#.xyzw
    // nothing follows these
    NOTHING = 0x0000d000,        // null
    THREAD_ID_MASK = 0x00020032, // vThreadID.xy, declared
    THREAD_ID = 0x00020546,      // vThreadID.xyyy
    // four values follow
    IMMEDIATE = 0x00004002,
};

static uint32_t bits(float value) {
    uint32_t result;
    memcpy(&result, &value, sizeof(result));
    return result;
}

static void instruction(Tokens &code, uint32_t opcode, const Tokens &operands) {
    code.push_back(opcode | ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(operands.size() + 1));
    code.insert(code.end(), operands.begin(), operands.end());
}

static void add_chunk(std::vector<Tokens> &chunks, const char *name, const Tokens &content) {
    Tokens chunk(2);
    memcpy(&chunk[0], name, 4);
    chunk[1] = content.size() * 4;
    chunk.insert(chunk.end(), content.begin(), content.end());
    chunks.push_back(chunk);
}

struct Parameter {
    const char *name;
    uint32_t system_value;
};

// Parameters are four floats each, in registers 0, 1, ... The masks are of the components a parameter has, and of those
// a shader reads of an input or never writes of an output.
static Tokens signature(const std::vector<Parameter> &parameters, uint32_t masks) {
    Tokens result = { (uint32_t)parameters.size(), 8 };
    std::string names;
    for (uint32_t i = 0; i < parameters.size(); i++) {
        uint32_t name = 8 + parameters.size() * 24 + names.size();
        result.insert(result.end(), { name, 0, parameters[i].system_value, 3 /* float */, i, masks });
        names += parameters[i].name;
        names += '\0';
    }
    names.resize((names.size() + 3) / 4 * 4);
    size_t end = result.size();
    result.resize(end + names.size() / 4);
    memcpy(result.data() + end, names.data(), names.size());
    return result;
}

static Tokens container(D3D10_SB_TOKENIZED_PROGRAM_TYPE type, const std::vector<Parameter> &inputs,
                        const std::vector<Parameter> &outputs, const Tokens &code) {
    Tokens program = { (uint32_t)type << 16 | 0x50, (uint32_t)code.size() + 2 };
    program.insert(program.end(), code.begin(), code.end());
    std::vector<Tokens> chunks;
    add_chunk(chunks, "ISGN", signature(inputs, 0x0f0f));
    add_chunk(chunks, "OSGN", signature(outputs, 0x000f));
    add_chunk(chunks, "SHEX", program);

    Tokens result(8 + chunks.size());
    memcpy(&result[0], "DXBC", 4);
    result[5] = 1;
    result[7] = chunks.size();
    for (size_t i = 0; i < chunks.size(); i++) {
        result[8 + i] = result.size() * 4;
        result.insert(result.end(), chunks[i].begin(), chunks[i].end());
    }
    result[6] = result.size() * 4;
    return result;
}

// Work that takes a compiler some time, on r0. Each seed makes another shader.
static void busy_work(Tokens &code, int seed) {
    for (int i = 0; i < 4; i++) {
        float factor = 0.5f + 0.01f * seed + 0.1f * i;
        instruction(code, D3D10_SB_OPCODE_SINCOS, { NOTHING, TEMP_MASK, 1, TEMP, 0 });
        instruction(code, D3D10_SB_OPCODE_MAD, { TEMP_MASK, 0, TEMP, 1, IMMEDIATE, bits(factor), bits(factor + 0.1f),
                                                 bits(factor + 0.2f), bits(factor + 0.3f), TEMP, 0 });
    }
}

static Tokens vertex_shader(int seed) {
    const uint32_t POSITION = 1;
    Tokens code;
    instruction(code, D3D10_SB_OPCODE_DCL_GLOBAL_FLAGS | D3D10_SB_GLOBAL_FLAG_REFACTORING_ALLOWED, {});
    instruction(code, D3D10_SB_OPCODE_DCL_INPUT, { INPUT_MASK, 0 });
    instruction(code, D3D10_SB_OPCODE_DCL_OUTPUT_SIV, { OUTPUT_MASK, 0, POSITION });
    instruction(code, D3D10_SB_OPCODE_DCL_OUTPUT, { OUTPUT_MASK, 1 });
    instruction(code, D3D10_SB_OPCODE_DCL_TEMPS, { 2 });
    instruction(code, D3D10_SB_OPCODE_MOV, { TEMP_MASK, 0, INPUT, 0 });
    busy_work(code, seed);
    instruction(code, D3D10_SB_OPCODE_MOV, { OUTPUT_MASK, 0, INPUT, 0 });
    instruction(code, D3D10_SB_OPCODE_MOV, { OUTPUT_MASK, 1, TEMP, 0 });
    instruction(code, D3D10_SB_OPCODE_RET, {});
    return container(D3D10_SB_VERTEX_SHADER, { { "POSITION", 0 } }, { { "SV_Position", POSITION }, { "TEXCOORD", 0 } },
                     code);
}

static Tokens pixel_shader(int seed) {
    Tokens code;
    instruction(code, D3D10_SB_OPCODE_DCL_GLOBAL_FLAGS | D3D10_SB_GLOBAL_FLAG_REFACTORING_ALLOWED, {});
    uint32_t linear = ENCODE_D3D10_SB_INPUT_INTERPOLATION_MODE(D3D10_SB_INTERPOLATION_LINEAR);
    instruction(code, D3D10_SB_OPCODE_DCL_INPUT_PS | linear, { INPUT_MASK, 1 });
    instruction(code, D3D10_SB_OPCODE_DCL_OUTPUT, { OUTPUT_MASK, 0 });
    instruction(code, D3D10_SB_OPCODE_DCL_TEMPS, { 2 });
    instruction(code, D3D10_SB_OPCODE_MOV, { TEMP_MASK, 0, INPUT, 1 });
    busy_work(code, seed);
    instruction(code, D3D10_SB_OPCODE_FRC, { OUTPUT_MASK, 0, TEMP, 0 });
    instruction(code, D3D10_SB_OPCODE_RET, {});
    return container(D3D10_SB_PIXEL_SHADER, { { "SV_Position", 1 }, { "TEXCOORD", 0 } }, { { "SV_Target", 0 } }, code);
}

static Tokens compute_shader(int seed) {
    const uint32_t FOUR_FLOATS = 0x5555;
    Tokens code;
    instruction(code, D3D10_SB_OPCODE_DCL_GLOBAL_FLAGS | D3D10_SB_GLOBAL_FLAG_REFACTORING_ALLOWED, {});
    uint32_t texture_2d = ENCODE_D3D10_SB_RESOURCE_DIMENSION(D3D10_SB_RESOURCE_DIMENSION_TEXTURE2D);
    instruction(code, D3D11_SB_OPCODE_DCL_UNORDERED_ACCESS_VIEW_TYPED | texture_2d, { UAV, 0, FOUR_FLOATS });
    instruction(code, D3D10_SB_OPCODE_DCL_INPUT, { THREAD_ID_MASK });
    instruction(code, D3D10_SB_OPCODE_DCL_TEMPS, { 2 });
    instruction(code, D3D11_SB_OPCODE_DCL_THREAD_GROUP, { 8, 8, 1 });
    instruction(code, D3D10_SB_OPCODE_UTOF, { TEMP_MASK, 0, THREAD_ID });
    busy_work(code, seed);
    instruction(code, D3D10_SB_OPCODE_FRC, { TEMP_MASK, 0, TEMP, 0 });
    instruction(code, D3D11_SB_OPCODE_STORE_UAV_TYPED, { UAV_MASK, 0, THREAD_ID, TEMP, 0 });
    instruction(code, D3D10_SB_OPCODE_RET, {});
    return container(D3D11_SB_COMPUTE_SHADER, {}, {}, code);
}

// ---------------- a session ----------------

static const int DRAWS = 64;        // each with its own pipeline, into its own tile
static const int DISPATCHES = 32;   // as many again without a tile: they write the texture's first 8 by 8 pixels
static const UINT TILE = 8;
static const UINT SIDE = 64;

using Clock = std::chrono::steady_clock;

static double milliseconds_since(Clock::time_point begin) {
    return std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
}

static void require(HRESULT result, const char *what) {
    if (SUCCEEDED(result))
        return;
    fprintf(stderr, "FAILED %s: 0x%08x\n", what, (unsigned)result);
    exit(1);
}

extern "C" void MTLSetShaderCachePath(CFStringRef path);   // where Metal keeps the pipelines it compiled

struct Session {
    ID3D11Device *device = nullptr;
    ID3D11DeviceContext *context = nullptr;
    ID3D11Texture2D *target = nullptr;
    ID3D11RenderTargetView *target_view = nullptr;
    ID3D11UnorderedAccessView *storage_view = nullptr;
    ID3D11InputLayout *layout = nullptr;
    ID3D11BlendState *blend_states[2] = {};
    ID3D11Query *finished = nullptr;
    std::vector<ID3D11VertexShader *> vertex_shaders;
    std::vector<ID3D11PixelShader *> pixel_shaders;
    std::vector<ID3D11ComputeShader *> compute_shaders;

    void create_resources();
    void create_shaders();
    void use_pipeline(int number);
    void finish_frame();
    std::string pixels();
    void release();
};

void Session::create_resources() {
    require(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
                              nullptr, &context), "D3D11CreateDevice");
    D3D11_TEXTURE2D_DESC texture = {};
    texture.Width = texture.Height = SIDE;
    texture.MipLevels = texture.ArraySize = texture.SampleDesc.Count = 1;
    texture.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    texture.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS;
    require(device->CreateTexture2D(&texture, nullptr, &target), "CreateTexture2D");
    require(device->CreateRenderTargetView(target, nullptr, &target_view), "CreateRenderTargetView");
    require(device->CreateUnorderedAccessView(target, nullptr, &storage_view), "CreateUnorderedAccessView");

    const float corners[3][4] = { { -1, -1, 0, 1 }, { -1, 3, 0, 1 }, { 3, -1, 0, 1 } };
    D3D11_BUFFER_DESC buffer = {};
    buffer.ByteWidth = sizeof(corners);
    buffer.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_SUBRESOURCE_DATA content = { corners, 0, 0 };
    ID3D11Buffer *vertices = nullptr;
    require(device->CreateBuffer(&buffer, &content, &vertices), "CreateBuffer");
    UINT stride = sizeof(corners[0]);
    UINT offset = 0;
    context->IASetVertexBuffers(0, 1, &vertices, &stride, &offset);
    vertices->Release();

    for (int blends = 0; blends < 2; blends++) {
        D3D11_BLEND_DESC blend = {};
        blend.RenderTarget[0] = { blends, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE,
                                  D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL };
        require(device->CreateBlendState(&blend, &blend_states[blends]), "CreateBlendState");
    }
    D3D11_QUERY_DESC query = { D3D11_QUERY_EVENT, 0 };
    require(device->CreateQuery(&query, &finished), "CreateQuery");
}

void Session::create_shaders() {
    for (int i = 0; i < DRAWS; i++) {
        Tokens code = vertex_shader(i);
        ID3D11VertexShader *vertex = nullptr;
        require(device->CreateVertexShader(code.data(), code.size() * 4, nullptr, &vertex), "CreateVertexShader");
        vertex_shaders.push_back(vertex);
        if (!layout) {
            D3D11_INPUT_ELEMENT_DESC position = { "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0,
                                                  D3D11_INPUT_PER_VERTEX_DATA, 0 };
            require(device->CreateInputLayout(&position, 1, code.data(), code.size() * 4, &layout), "CreateInputLayout");
        }
        code = pixel_shader(i);
        ID3D11PixelShader *pixel = nullptr;
        require(device->CreatePixelShader(code.data(), code.size() * 4, nullptr, &pixel), "CreatePixelShader");
        pixel_shaders.push_back(pixel);
    }
    for (int i = 0; i < DISPATCHES; i++) {
        Tokens code = compute_shader(i);
        ID3D11ComputeShader *compute = nullptr;
        require(device->CreateComputeShader(code.data(), code.size() * 4, nullptr, &compute), "CreateComputeShader");
        compute_shaders.push_back(compute);
    }
}

void Session::use_pipeline(int number) {
    if (number >= DRAWS) {
        ID3D11RenderTargetView *no_target = nullptr;
        context->OMSetRenderTargets(1, &no_target, nullptr);
        context->CSSetUnorderedAccessViews(0, 1, &storage_view, nullptr);
        context->CSSetShader(compute_shaders[number - DRAWS], nullptr, 0);
        context->Dispatch(1, 1, 1);
        ID3D11UnorderedAccessView *no_storage = nullptr;
        context->CSSetUnorderedAccessViews(0, 1, &no_storage, nullptr);
        return;
    }
    const float black[4] = {};
    D3D11_VIEWPORT tile = { float(number % 8 * TILE), float(number / 8 * TILE), TILE, TILE, 0, 1 };
    context->RSSetViewports(1, &tile);
    context->OMSetRenderTargets(1, &target_view, nullptr);
    context->OMSetBlendState(blend_states[number % 2], black, ~0u);
    context->IASetInputLayout(layout);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(vertex_shaders[number], nullptr, 0);
    context->PSSetShader(pixel_shaders[number], nullptr, 0);
    context->Draw(3, 0);
}

void Session::finish_frame() {
    context->End(finished);
    context->Flush();
    while (context->GetData(finished, nullptr, 0, 0) == S_FALSE)
        usleep(50);
}

std::string Session::pixels() {
    D3D11_TEXTURE2D_DESC texture;
    target->GetDesc(&texture);
    texture.Usage = D3D11_USAGE_STAGING;
    texture.BindFlags = 0;
    texture.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *staging = nullptr;
    require(device->CreateTexture2D(&texture, nullptr, &staging), "CreateTexture2D (staging)");
    context->CopyResource(staging, target);
    D3D11_MAPPED_SUBRESOURCE mapped;
    require(context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped), "Map");
    std::string result;
    for (UINT y = 0; y < SIDE; y++)
        result.append((const char *)mapped.pData + y * mapped.RowPitch, SIDE * 4);
    context->Unmap(staging, 0);
    staging->Release();
    return result;
}

void Session::release() {
    context->ClearState();
    for (auto shader : vertex_shaders)
        shader->Release();
    for (auto shader : pixel_shaders)
        shader->Release();
    for (auto shader : compute_shaders)
        shader->Release();
    for (IUnknown *object : std::initializer_list<IUnknown *>{ blend_states[0], blend_states[1], finished, layout,
                                                               storage_view, target_view, target, context, device })
        object->Release();
}

// Creates all shaders, as a game does while it loads a level, and `loading_ms` later uses one new pipeline per frame.
static int run_session(const char *metal_cache, int loading_ms, const char *pixels_path) {
    CFStringRef path = CFStringCreateWithCString(nullptr, metal_cache, kCFStringEncodingUTF8);
    MTLSetShaderCachePath(path);
    Session session;
    session.create_resources();
    const float black[4] = {};
    session.context->ClearRenderTargetView(session.target_view, black);
    session.finish_frame();
    session.create_shaders();
    usleep(loading_ms * 1000);

    double total = 0;
    double longest = 0;
    for (int i = 0; i < DRAWS + DISPATCHES; i++) {
        auto begin = Clock::now();
        session.use_pipeline(i);
        session.finish_frame();
        double frame = milliseconds_since(begin);
        total += frame;
        longest = std::max(longest, frame);
    }
    fprintf(stderr, "Frames: %.1f ms, longest %.1f ms\n", total, longest);

    // the waits of the last second are reported by the first pipeline used after it
    sleep(1);
    session.use_pipeline(DRAWS + DISPATCHES - 1);
    session.finish_frame();
    write_file(pixels_path, session.pixels());
    session.release();
    return 0;
}

// ---------------- the sessions compared ----------------

struct Result {
    bool finished = false;
    int on_record = 0;
    int waits = 0;
    double waited_ms = 0;
    double frames_ms = 0;
    double longest_frame_ms = 0;
    std::string pixels;
};

static Result read_result(const fs::path &log, const fs::path &pixels) {
    Result result;
    std::ifstream file(log);
    std::string line;
    while (std::getline(file, line)) {
        int waits;
        double waited;
        if (const char *found = strstr(line.c_str(), "Pipeline waits: ")) {
            if (sscanf(found, "Pipeline waits: %d in %lf ms", &waits, &waited) == 2) {
                result.waits += waits;
                result.waited_ms += waited;
            }
        }
        if (const char *found = strstr(line.c_str(), "Pipeline prewarm: "))
            sscanf(found, "Pipeline prewarm: %d", &result.on_record);
        if (const char *found = strstr(line.c_str(), "Frames: "))
            sscanf(found, "Frames: %lf ms, longest %lf ms", &result.frames_ms, &result.longest_frame_ms);
    }
    result.pixels = read_file(pixels);
    return result;
}

struct SessionRunner {
    const char *program;
    fs::path folder;
    int number = 0;

    // `cache` holds everything that is kept between sessions: our record, DXMT's shaders and Metal's pipelines.
    Result run(const char *what, const fs::path &cache, bool prewarm, int loading_ms) {
        fs::path log = folder / ("session" + std::to_string(number++) + ".log");
        fs::path pixels = fs::path(log).replace_extension("pixels");
        fs::create_directories(cache / "metal");
        pid_t child = fork();
        if (!child) {
            std::string config = "d3d11.pipelineTiming=True;d3d11.pipelinePrewarm=";
            config += prewarm ? "True" : "False";
            setenv("DXMT_CONFIG", config.c_str(), 1);
            setenv("DXMT_SHADER_CACHE_PATH", cache.c_str(), 1);
            setenv("DXMT_LOG_PATH", "none", 1);
            freopen(log.c_str(), "w", stderr);
            execl(program, program, "session", (cache / "metal").c_str(), std::to_string(loading_ms).c_str(),
                  pixels.c_str(), nullptr);
            _exit(127);
        }
        int status = 0;
        waitpid(child, &status, 0);
        Result result = read_result(log, pixels);
        result.finished = WIFEXITED(status) && WEXITSTATUS(status) == 0;
        printf("       %-44s %3d on record, %3d waits, %7.1f ms waited, longest frame %6.1f ms\n", what,
               result.on_record, result.waits, result.waited_ms, result.longest_frame_ms);
        fflush(stdout);
        return result;
    }
};

static void copy_record(const fs::path &from, const fs::path &to) {
    fs::create_directories(to);
    fs::copy_file(from / "pipelines.bin", to / "pipelines.bin");
}

static void test_sessions(const char *program, const fs::path &folder) {
    const int ALL = DRAWS + DISPATCHES;
    const int LOADING_MS = 3000;
    SessionRunner runner{ program, folder };

    Result first = runner.run("first run", folder / "cache", true, LOADING_MS);
    check(first.finished && first.on_record == 0 && first.waits > 0, "a session without a record waits for pipelines");
    bool drew = std::any_of(first.pixels.begin(), first.pixels.end(), [](char byte) { return byte != 0; });
    check(first.pixels.size() == SIDE * SIDE * 4 && drew, "and draws");

    // An update of macOS or of the shader translator empties the other caches.
    copy_record(folder / "cache", folder / "updated");
    copy_record(folder / "cache", folder / "updated-no-loading");
    Result updated = runner.run("only the record is left", folder / "updated", true, LOADING_MS);
    check(updated.on_record == ALL, "every pipeline is on record");
    check(updated.finished && updated.waited_ms < first.waited_ms / 10, "with it, there is next to nothing to wait for");
    check(updated.pixels == first.pixels, "and the pixels are the same");
    Result hurried = runner.run("the same, drawing right after loading", folder / "updated-no-loading", true, 0);
    check(hurried.finished && hurried.pixels == first.pixels, "drawing while pipelines are being built works");

    Result warm = runner.run("all caches there, prewarm off", folder / "cache", false, LOADING_MS);
    Result warm_record = runner.run("all caches there, prewarm on", folder / "cache", true, LOADING_MS);
    check(warm.pixels == first.pixels && warm_record.pixels == first.pixels, "the pixels are the same");
    check(warm_record.on_record == ALL, "using the pipelines again adds nothing to the record");

    const fs::path record = folder / "cache/pipelines.bin";
    write_file(record, with_impossible_values(read_file(record)));
    Result impossible = runner.run("impossible values in the record", folder / "cache", true, 0);
    // a compute pipeline's record has no values
    check(impossible.finished && impossible.on_record == DISPATCHES && impossible.pixels == first.pixels,
          "records with impossible values are ignored");

    write_file(record, "not a record");
    Result damaged = runner.run("the record damaged", folder / "cache", true, 0);
    check(damaged.finished && damaged.on_record == 0 && damaged.pixels == first.pixels, "a damaged record is ignored");
    Result replaced = runner.run("the session after that", folder / "cache", true, 0);
    check(replaced.on_record == ALL, "and replaced");
}

int main(int argc, char **argv) {
    if (argc == 5 && !strcmp(argv[1], "session"))
        return run_session(argv[2], atoi(argv[3]), argv[4]);
    if (argc != 2) {
        fprintf(stderr, "usage: %s <empty folder>\n", argv[0]);
        return 2;
    }
    fs::path folder = fs::absolute(argv[1]);
    test_file(folder);
    test_sessions(argv[0], folder);
    printf(failures ? "FAILED\n" : "all ok\n");
    return failures ? 1 : 0;
}
