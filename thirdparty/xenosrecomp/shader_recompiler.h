#pragma once

#include "shader.h"
#include "shader_code.h"

struct StringBuffer
{
    std::string out;

    template<class... Args>
    void print(fmt::format_string<Args...> fmt, Args&&... args)
    {
        fmt::vformat_to(std::back_inserter(out), fmt.get(), fmt::make_format_args(args...));
    }

    template<class... Args>
    void println(fmt::format_string<Args...> fmt, Args&&... args)
    {
        fmt::vformat_to(std::back_inserter(out), fmt.get(), fmt::make_format_args(args...));
        out += '\n';
    }
};

struct ShaderRecompiler : StringBuffer
{
    uint32_t indentation = 0;
    bool isPixelShader = false;
    const uint8_t* constantTableData = nullptr;
    std::unordered_map<uint32_t, VertexElement> vertexElements;
    std::unordered_map<uint32_t, std::string> interpolators;
    std::unordered_map<uint32_t, const ConstantInfo*> float4Constants;
    std::unordered_map<uint32_t, const char*> boolConstants;
    std::unordered_map<uint32_t, const char*> samplers;
    std::unordered_map<uint32_t, uint32_t> ifEndLabels;
    uint32_t specConstantsMask = 0;
    bool usesPointSizeExport = false; // rally
    // rally: the second word of each vertex fetch, by the instruction's address
    // (its low twelve bits are the component order the fetch reads with).
    std::unordered_map<uint32_t, uint32_t> vertexFetchWord1;

    // rally: the console starts a vertex shader with the vertex's number in r0.x,
    // and a vertex fetch reads the record its source register names. Nearly
    // every shader fetches by r0.x as it is and never looks at it otherwise,
    // which is what the host's vertex inputs do. usesVertexNumber: the shader
    // also computes with the number, so it has an extra input, iVertexNumber
    // (semantic VERTEXNUMBER, at the lowest location the shader's other inputs
    // leave free). vertexFetchDivisor: by the fetch's address, N, a power of
    // two, for "record floor(vertex number / N)" (1 = the vertex's own);
    // 0 = any other index, which the host's inputs cannot be fed for. Whoever fills the inputs has to honour both.
    bool usesVertexNumber = false;
    std::unordered_map<uint32_t, uint32_t> vertexFetchDivisor;
    void analyseVertexNumber(const uint8_t* shaderData);

#ifdef UNLEASHED_RECOMP
    bool hasMtxProjection = false;
    bool hasMtxPrevInvViewProjection = false;
#endif

    void indent()
    {
        for (uint32_t i = 0; i < indentation; i++)
            out += '\t';
    }

    void printDstSwizzle(uint32_t dstSwizzle, bool operand);
    void printDstSwizzle01(uint32_t dstRegister, uint32_t dstSwizzle);

    void recompile(const VertexFetchInstruction& instr, uint32_t address);
    void recompile(const TextureFetchInstruction& instr, bool bicubic);
    void recompile(const AluInstruction& instr);

    void recompile(const uint8_t* shaderData, const std::string_view& include);
};
