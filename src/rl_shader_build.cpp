// SEGA Rally Online Arcade -- translating one of the game's shaders on the
// player's machine.
//
// The game's shaders are its data, so a translated set cannot be shipped: the
// player's copy of the game is where they come from. This is what
// scripts/build_shader_cache.py does with the XenosRecomp and dxc programs,
// done inside the game: XenosRecomp's translator (thirdparty/xenosrecomp, built
// in) turns the container into HLSL, and the DirectX shader compiler
// (dxcompiler.dll, loaded from beside the executable if it is there) turns that
// into SPIR-V for Vulkan or DXIL for D3D12. What the renderer needs to know
// about the shader is read from the HLSL the same way the script reads it, so
// a shader built here and one built by the script give the same entry.
//
// Windows only so far: the other systems load the compiler another way.

#include "rl_shader_build.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <tuple>

#include <fmt/format.h>

#include "pch.h"   // thirdparty/xenosrecomp: what its headers expect before them
#include "shader_recompiler.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <unknwn.h>
#include <objidl.h>
#include <dxcapi.h>
#elif defined(__linux__)
#include <dlfcn.h>
#include <unistd.h>
#include <climits>
#include <dxcapi.h>   // with WinAdapter.h beside it for the Windows types
#endif

namespace rl_shader_build {
namespace {

// thirdparty/xenosrecomp/shader_common.h as text: the translator puts it at
// the top of every shader it writes.
const char kShaderCommon[] =
#include "rl_shader_common_text.inc"
    ;

#if defined(__linux__)

using CreateInstanceProc = HRESULT (*)(REFCLSID, REFIID, LPVOID*);
CreateInstanceProc g_create_instance = nullptr;

// libdxcompiler.so from beside the executable, else wherever the loader finds
// one. Only SPIR-V is made on Linux, so there is no signing library to load.
bool LoadCompiler() {
    static std::once_flag once;
    std::call_once(once, [] {
        std::string dir;
        char exe[PATH_MAX] = {};
        const ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
        if (n > 0) {
            dir.assign(exe, size_t(n));
            const size_t slash = dir.find_last_of('/');
            dir = slash == std::string::npos ? std::string() : dir.substr(0, slash + 1);
        }
        void* library = dlopen((dir + "libdxcompiler.so").c_str(), RTLD_NOW | RTLD_LOCAL);
        if (library == nullptr) library = dlopen("libdxcompiler.so", RTLD_NOW | RTLD_LOCAL);
        if (library != nullptr) {
            g_create_instance = reinterpret_cast<CreateInstanceProc>(dlsym(library, "DxcCreateInstance"));
        }
    });
    return g_create_instance != nullptr;
}

#elif defined(_WIN32)

using CreateInstanceProc = HRESULT(__stdcall*)(REFCLSID, REFIID, LPVOID*);
CreateInstanceProc g_create_instance = nullptr;
std::string g_compiler_version;     // of dxcompiler.dll: "1.8.2407.7"; empty: not there, or it does not say
bool g_signs_by_itself = false;

// The version in a file's resources, and whether that DirectX shader compiler signs what
// it makes without a dxil.dll. By Microsoft's release notes: until 1.8.2407 it cannot;
// 1.8.2502 can, but still uses a dxil.dll it finds; from 1.8.2505 on it always signs with
// what is built into it. For any other kind a dxil.dll beside the game is loaded; whether
// signing works is not read from the version but tried (SignsDxil). (1.8.2505.32 still
// loads a dxil.dll it can reach by name. It is not needed: with none within reach all of
// the game's 1,056 shaders were made and signed.)
void ReadVersion(const std::wstring& path) {
    DWORD ignored = 0;
    const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &ignored);
    std::vector<uint8_t> data(size);
    VS_FIXEDFILEINFO* info = nullptr;
    UINT length = 0;
    if (size == 0 || !GetFileVersionInfoW(path.c_str(), 0, size, data.data()) ||
        !VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &length) || info == nullptr) {
        return;
    }
    uint32_t v[4] = {HIWORD(info->dwFileVersionMS), LOWORD(info->dwFileVersionMS), HIWORD(info->dwFileVersionLS),
                     LOWORD(info->dwFileVersionLS)};
    // RL_TEST_DXC_VERSION=1.8.2505.0: as if the file were of that version, a test; anything
    // that is no version: as if it did not say.
    if (const char* test = std::getenv("RL_TEST_DXC_VERSION");
        test != nullptr && std::sscanf(test, "%u.%u.%u.%u", &v[0], &v[1], &v[2], &v[3]) != 4) {
        return;
    }
    g_compiler_version = fmt::format("{}.{}.{}.{}", v[0], v[1], v[2], v[3]);
    g_signs_by_itself = std::tie(v[0], v[1], v[2]) >= std::make_tuple(1u, 8u, 2505u);
}

bool LoadCompiler() {
    static std::once_flag once;
    std::call_once(once, [] {
        wchar_t exe[MAX_PATH] = {};
        const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring dir(exe, n);
        const size_t slash = dir.find_last_of(L"\\/");
        dir = slash == std::wstring::npos ? std::wstring() : dir.substr(0, slash + 1);
        ReadVersion(dir + L"dxcompiler.dll");
        // An older compiler: dxil.dll first, by its full path. The compiler asks for it
        // by name only, and it signs the DXIL (D3D12 refuses an unsigned shader).
        if (!g_signs_by_itself) LoadLibraryW((dir + L"dxil.dll").c_str());
        if (HMODULE library = LoadLibraryW((dir + L"dxcompiler.dll").c_str())) {
            g_create_instance = reinterpret_cast<CreateInstanceProc>(GetProcAddress(library, "DxcCreateInstance"));
        }
    });
    return g_create_instance != nullptr;
}

#endif

#if defined(_WIN32) || defined(__linux__)

// One compiler object for each thread that builds: the object is not made for
// several threads at once.
IDxcCompiler3* ThreadCompiler() {
    thread_local IDxcCompiler3* compiler = nullptr;
    if (compiler == nullptr && LoadCompiler()) {
        if (FAILED(g_create_instance(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler)))) compiler = nullptr;
    }
    return compiler;
}

bool Compile(const std::string& source, bool pixel, bool spirv, std::vector<uint8_t>& out, std::string& error) {
    IDxcCompiler3* compiler = ThreadCompiler();
    if (compiler == nullptr) {
        error = "the shader compiler could not be started";
        return false;
    }
    DxcBuffer buffer{};
    buffer.Ptr = source.data();
    buffer.Size = source.size();
    buffer.Encoding = DXC_CP_UTF8;
    const wchar_t* args[16] = {};
    uint32_t count = 0;
    args[count++] = L"-T";
    args[count++] = pixel ? L"ps_6_0" : L"vs_6_0";
    args[count++] = L"-E";
    args[count++] = L"main";
    args[count++] = L"-HV";
    args[count++] = L"2021";
    args[count++] = L"-all-resources-bound";
    if (spirv) {
        // As XenosRecomp compiles for Vulkan: the vertex shaders with Y turned over.
        args[count++] = L"-spirv";
        args[count++] = L"-fvk-use-dx-layout";
        if (!pixel) args[count++] = L"-fvk-invert-y";
        args[count++] = L"-Qstrip_debug";
    }
    IDxcResult* result = nullptr;
    if (FAILED(compiler->Compile(&buffer, args, count, nullptr, IID_PPV_ARGS(&result))) || result == nullptr) {
        error = "the shader compiler refused the call";
        return false;
    }
    HRESULT status = E_FAIL;
    result->GetStatus(&status);
    bool ok = false;
    if (SUCCEEDED(status)) {
        IDxcBlob* object = nullptr;
        if (SUCCEEDED(result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&object), nullptr)) && object != nullptr) {
            const auto* p = static_cast<const uint8_t*>(object->GetBufferPointer());
            out.assign(p, p + object->GetBufferSize());
            object->Release();
            ok = !out.empty();
        }
        if (!ok) error = "the shader compiler gave nothing back";
    } else {
        IDxcBlobUtf8* messages = nullptr;
        if (SUCCEEDED(result->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&messages), nullptr)) && messages != nullptr) {
            error.assign(messages->GetStringPointer(), std::min<size_t>(messages->GetStringLength(), 600));
            messages->Release();
        } else {
            error = "the shader did not compile";
        }
    }
    result->Release();
    if (ok && !spirv) {
        // A DXIL container that was not signed has a hash of zeros.
        const bool dxbc = out.size() >= 20 && std::memcmp(out.data(), "DXBC", 4) == 0;
        const bool is_signed = dxbc && std::any_of(out.begin() + 4, out.begin() + 20, [](uint8_t b) { return b != 0; });
        if (!is_signed) {
            error = "the DXIL was not signed";
            return false;
        }
    }
    return ok;
}

#else

bool LoadCompiler() { return false; }
bool Compile(const std::string&, bool, bool, std::vector<uint8_t>&, std::string& error) {
    error = "shaders cannot be built on this system yet";
    return false;
}

#endif

uint32_t BE32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}

bool WordChar(char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; }

// What the script reads out of the HLSL, the same way: which samplers the
// shader reads and how far it reads its float constants.
uint32_t FlagsFromSource(const std::string& source, bool vertex) {
    static const char* const kSuffixes[3] = {"_Texture2DDescriptorIndex", "_Texture3DDescriptorIndex",
                                             "_TextureCubeDescriptorIndex"};
    std::map<std::string, uint32_t> sampler_of;   // name -> sampler, from the #define lines
    std::set<std::string> used;                   // names anywhere else
    bool computed_index = false;                  // a register picked by a0: any of the 256
    size_t at = 0;
    while (at < source.size()) {
        size_t end = source.find('\n', at);
        if (end == std::string::npos) end = source.size();
        const std::string_view line(source.data() + at, end - at);
        at = end + 1;
        const bool define = line.substr(0, 7) == "#define";
        for (const char* suffix : kSuffixes) {
            const size_t suffix_len = std::strlen(suffix);
            size_t p = 0;
            while ((p = line.find(suffix, p)) != std::string_view::npos) {
                size_t start = p;
                while (start > 0 && WordChar(line[start - 1])) --start;
                const std::string name(line.substr(start, p - start));
                const size_t after = p + suffix_len;
                p = after;
                if (name.empty() || (after < line.size() && WordChar(line[after]))) continue;
                if (!define) {
                    used.insert(name);
                    continue;
                }
                // "#define <name>_Texture2DDescriptorIndex ... SharedConstants + <4 * sampler>)"
                // (the 3D ones at + 64, the cube ones at + 128).
                const size_t plus = line.find("SharedConstants + ", after);
                if (start != 8 || plus == std::string_view::npos) continue;
                uint32_t n = 0;
                size_t d = plus + 18;
                bool digits = false;
                while (d < line.size() && std::isdigit(static_cast<unsigned char>(line[d])) != 0) {
                    n = n * 10 + uint32_t(line[d++] - '0');
                    digits = true;
                }
                if (digits && d < line.size() && line[d] == ')') sampler_of[name] = (n % 64) / 4;
            }
        }
        if (!define && !computed_index) {
            // "a0" as a word inside a pair of brackets with no brackets between.
            size_t p = 0;
            while ((p = line.find("a0", p)) != std::string_view::npos) {
                const bool word = (p == 0 || !WordChar(line[p - 1])) && (p + 2 >= line.size() || !WordChar(line[p + 2]));
                if (word) {
                    size_t l = p;
                    bool open = false;
                    while (l > 0) {
                        --l;
                        if (line[l] == '(') { open = true; break; }
                        if (line[l] == ')') break;
                    }
                    bool close = false;
                    for (size_t r = p + 2; r < line.size(); ++r) {
                        if (line[r] == ')') { close = true; break; }
                        if (line[r] == '(') break;
                    }
                    if (open && close) computed_index = true;
                }
                p += 2;
            }
        }
    }
    uint32_t flags = vertex ? 1u : 0u;
    // (Only as an input: the shaders that compute with the vertex's number.)
    if (vertex && source.find(" : VERTEXNUMBER,") != std::string::npos) flags |= 16u;
    bool samplers_known = true;
    uint32_t samplers = 0;
    for (const std::string& name : used) {
        const auto it = sampler_of.find(name);
        if (it == sampler_of.end()) samplers_known = false;
        else samplers |= 1u << it->second;
    }
    if (samplers_known) flags |= 2u | ((samplers & 0xFFFFu) << 8);

    if (!computed_index) {
        // The end of the last constant its table declares:
        // "float4 name[N] : packoffset(cR)" in the stage's cbuffer.
        size_t block = source.find(vertex ? "cbuffer VertexShaderConstants" : "cbuffer PixelShaderConstants");
        const size_t other = source.find(vertex ? "cbuffer PixelShaderConstants" : "cbuffer VertexShaderConstants");
        block = std::min(block, other);
        uint32_t last = 0;
        if (block != std::string::npos) {
            const size_t open = source.find('{', block), close = source.find('}', block);
            if (open != std::string::npos && close != std::string::npos && open < close) {
                const std::string_view body(source.data() + open, close - open);
                size_t p = 0;
                while ((p = body.find("packoffset(c", p)) != std::string_view::npos) {
                    uint32_t reg = 0;
                    size_t d = p + 12;
                    while (d < body.size() && std::isdigit(static_cast<unsigned char>(body[d])) != 0) {
                        reg = reg * 10 + uint32_t(body[d++] - '0');
                    }
                    // Back over " : " to the name, and "[N]" if it is an array.
                    size_t b = p;
                    while (b > 0 && (body[b - 1] == ' ' || body[b - 1] == '\t')) --b;
                    uint32_t count = 1;
                    bool shaped = b > 0 && body[b - 1] == ':';
                    if (shaped) {
                        --b;
                        while (b > 0 && (body[b - 1] == ' ' || body[b - 1] == '\t')) --b;
                        if (b > 0 && body[b - 1] == ']') {
                            size_t e = b - 1, s = e;
                            while (s > 0 && std::isdigit(static_cast<unsigned char>(body[s - 1])) != 0) --s;
                            if (s > 0 && body[s - 1] == '[' && s < e) {
                                count = 0;
                                for (size_t k = s; k < e; ++k) count = count * 10 + uint32_t(body[k] - '0');
                            }
                        }
                        last = std::max(last, reg + count);
                    }
                    p = d;
                }
            }
        }
        if (last <= 256) flags |= 4u | (((last + 3) / 4) << 24);
    }
    return flags;
}

// The container's vertex element list: (usage, usage index, the address of the
// instruction that fetches it).
void ElementsFromContainer(const uint8_t* d, size_t size, const ShaderRecompiler& recompiler, std::vector<Element>& out) {
    if (size < 28) return;
    const uint32_t shader = BE32(d + 24);
    if (uint64_t(shader) + 36 > size) return;
    const uint32_t first = BE32(d + shader + 24), count = BE32(d + shader + 28);
    if (count > 64) return;
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t at = uint64_t(shader) + 36 + (uint64_t(first) + i) * 4;
        if (at + 4 > size) return;
        const uint32_t v = BE32(d + at);
        Element e;
        e.usage = uint8_t((v >> 12) & 0xF);
        e.usage_index = uint8_t((v >> 16) & 0xF);
        e.instruction = uint16_t(v & 0xFFF);
        const auto word = recompiler.vertexFetchWord1.find(e.instruction);
        e.swizzle = word != recompiler.vertexFetchWord1.end() ? uint16_t(word->second & 0xFFF) : uint16_t(0xFFFF);
        const auto divisor = recompiler.vertexFetchDivisor.find(e.instruction);
        e.divisor = divisor != recompiler.vertexFetchDivisor.end() && divisor->second <= 0xFFFF
                        ? uint16_t(divisor->second) : uint16_t(divisor != recompiler.vertexFetchDivisor.end() ? 0 : 1);
        out.push_back(e);
    }
}

}  // namespace

bool Available() { return LoadCompiler(); }

#if defined(_WIN32)
Signing SignsDxil() {
    Signing s;
    if (!LoadCompiler()) return s;
    s.version = g_compiler_version;
    s.by_itself = g_signs_by_itself;
    // One small shader, to see it done, whatever the version lets one expect.
    std::vector<uint8_t> out;
    s.works = Compile("float4 main() : SV_Position { return 0; }", false, false, out, s.error);
    s.dxil_loaded = GetModuleHandleW(L"dxil.dll") != nullptr;
    return s;
}
#endif

bool Build(const uint8_t* container, size_t size, bool want_spirv, bool want_dxil, Built& out, std::string& error) {
    if (container == nullptr || size < 64) {
        error = "not a shader container";
        return false;
    }
    ShaderRecompiler recompiler;
    recompiler.recompile(container, kShaderCommon);
    if (recompiler.out.empty()) {
        error = "the translator wrote nothing";
        return false;
    }
    const bool pixel = recompiler.isPixelShader;
    out = Built();
    out.spec_mask = recompiler.specConstantsMask;
    out.flags = FlagsFromSource(recompiler.out, !pixel);
    if (!pixel) ElementsFromContainer(container, size, recompiler, out.elements);

    if (want_spirv && !Compile(recompiler.out, pixel, true, out.spirv, error)) return false;
    if (want_dxil) {
        // D3D12 has no switches a pipeline can set, so one DXIL for each value
        // of the ones this shader has: every subset of its mask.
        uint32_t value = out.spec_mask;
        for (;;) {
            std::vector<uint8_t> blob;
            const std::string source = recompiler.out + "\nuint g_SpecConstants() { return " + std::to_string(value) + "; }\n";
            if (!Compile(source, pixel, false, blob, error)) return false;
            out.dxil.emplace_back(value, std::move(blob));
            if (value == 0) break;
            value = (value - 1) & out.spec_mask;
        }
        std::sort(out.dxil.begin(), out.dxil.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    }
    return true;
}

}  // namespace rl_shader_build
