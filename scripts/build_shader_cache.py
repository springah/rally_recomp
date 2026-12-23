#!/usr/bin/env python3
"""Translate the game's shaders for the native renderer.

Reads the Xbox 360 shader containers the game creates (a run with
RL_DUMP_SHADERS=1 writes them to rl_shaders/ beside the executable), runs
XenosRecomp on each one, and writes one file the renderer loads at start:
rally_shaders.bin, beside the executable. The file is made from the game's own
data on the machine that has the game; it is not part of this repository.

For each shader the file holds:
  - SPIR-V (smol-v encoded, as XenosRecomp writes it), for Vulkan, which takes
    the shader's switches ("spec constants") when the pipeline is made;
  - one signed DXIL per value of those switches, for D3D12, which cannot (the
    translator would otherwise emit a library, and D3D12 refuses a library as a
    pipeline shader);
  - for a vertex shader, its inputs: usage, usage index, the microcode
    instruction that fetches each one and that instruction's component order.

Shaders are keyed by the FNV-1a hash of the container, the hash the game's
build computes at run time (src/rl_d3d9_trace.cpp).

Usage:
  build_shader_cache.py <shaders_dir> <xenosrecomp_root> <out_file> <scratch_dir>
                        [--only <file with one hash or file name per line>]

<xenosrecomp_root> is a built XenosRecomp checkout with the fixes this
game needs (see docs/NOTES_native_renderer_plan.md).

File layout (little-endian):
  header    "RLSC", version (2), entry count, variant count, element count, 3 spare words
  entries   hash u64, flags u32 (bit 0: vertex shader; bit 1: bits 8-23 say
            which of the 16 samplers the shader reads; bit 2: bits 24-30 say
            how many blocks of four float constants it reads; bit 4: the
            vertex shader takes the vertex's number as an input), spec mask u32,
            spirv offset u32, spirv size u32, first variant u32, variant count u32,
            first element u32, element count u32                          (40 bytes)
  variants  spec value u32, dxil offset u32, dxil size u32                (12 bytes)
  elements  usage u8, usage index u8, instruction u16, swizzle u16, divisor u16  (8 bytes;
            the fetch reads record "vertex number / divisor", 0 = not understood)
  data      the blobs; offsets are from the start of the file
"""
import io
import os
import re
import struct
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

args = sys.argv[1:]
only = None
if "--only" in args:
    i = args.index("--only")
    only = set()
    for line in io.open(args[i + 1], encoding="utf-8"):
        m = re.search(r"([0-9a-fA-F]{16})", line)
        if m:
            only.add(m.group(1).lower())
    del args[i:i + 2]
if len(args) != 4:
    sys.exit(__doc__)
SHADERS, XR_ROOT, OUT, SCRATCH = args
XR = os.path.join(XR_ROOT, "build", "XenosRecomp", "XenosRecomp.exe")
HDR = os.path.join(XR_ROOT, "XenosRecomp", "shader_common.h")
ZSTD = os.path.join(XR_ROOT, "build", "thirdparty", "zstd", "build", "cmake", "programs", "zstd.exe")
DXC = os.path.join(XR_ROOT, "thirdparty", "dxc-bin", "bin", "x64", "dxc.exe")
for tool in (XR, HDR, ZSTD, DXC):
    if not os.path.exists(tool):
        sys.exit("missing: " + tool)


def fnv1a(b):
    h = 1469598103934665603
    for x in b:
        h = ((h ^ x) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return h


def arr(src, name):
    m = re.search(r"const uint8_t %s\[\] = \{(.*?)\};" % name, src, re.S)
    return bytes(int(x) for x in (y.strip() for y in m.group(1).split(",")) if x)


def unzstd(data, path):
    open(path + ".zst", "wb").write(data)
    subprocess.run([ZSTD, "-d", "-f", "-q", path + ".zst", "-o", path + ".bin"], check=True)
    return open(path + ".bin", "rb").read()


def vertex_elements(d):
    """The container's vertex element list: (usage, usage index, instruction)."""
    shader_off = struct.unpack_from(">I", d, 24)[0]
    field18, count = struct.unpack_from(">II", d, shader_off + 24)
    out = []
    for i in range(count):
        v = struct.unpack_from(">I", d, shader_off + 36 + (field18 + i) * 4)[0]
        out.append(((v >> 12) & 0xF, (v >> 16) & 0xF, v & 0xFFF))
    return out


def submasks(mask):
    out, sub = [], mask
    while True:
        out.append(sub)
        if sub == 0:
            break
        sub = (sub - 1) & mask
    return sorted(set(out))


class Failed(Exception):
    pass


def one(fn):
    """Everything for one container. Returns a dict, or raises Failed."""
    name = fn[:-4]
    container = open(os.path.join(SHADERS, fn), "rb").read()
    is_vs = (struct.unpack_from(">I", container, 0)[0] & 0xFF) == 1
    work = os.path.join(SCRATCH, name)
    os.makedirs(os.path.join(work, "in"), exist_ok=True)
    open(os.path.join(work, "in", fn), "wb").write(container)

    # The cache form: SPIR-V and the spec-constant mask.
    cache = os.path.join(work, "cache.cpp")
    r = subprocess.run([XR, os.path.join(work, "in"), cache, HDR], capture_output=True, text=True)
    if r.returncode != 0 or not os.path.exists(cache):
        raise Failed("%s: translation failed (exit %s) %s" % (fn, r.returncode, (r.stdout + r.stderr)[-300:]))
    src = io.open(cache, encoding="utf-8").read()
    rows = re.findall(r"\{ 0x([0-9A-Fa-f]+), (\d+), (\d+), (\d+), (\d+), (\d+) \}", src)
    if len(rows) != 1:
        raise Failed("%s: %d cache entries, expected 1" % (fn, len(rows)))
    _, _, _, so, ss, mask = rows[0]
    mask = int(mask)
    s_all = unzstd(arr(src, "g_compressedSpirvCache"), os.path.join(work, "spirv"))
    spirv = s_all[int(so):int(so) + int(ss)]

    # The HLSL form, compiled once per spec-constant value.
    hlsl = os.path.join(work, "shader.hlsl")
    r = subprocess.run([XR, os.path.join(work, "in", fn), hlsl, HDR], capture_output=True, text=True)
    if r.returncode != 0 or not os.path.exists(hlsl):
        raise Failed("%s: HLSL failed (exit %s) %s" % (fn, r.returncode, (r.stdout + r.stderr)[-300:]))
    # The translator prints each vertex fetch: its instruction and raw words.
    fetch_swizzle = {}
    for m in re.finditer(r"VFETCH addr=(\d+)\s+raw=([0-9A-Fa-f]+),([0-9A-Fa-f]+),([0-9A-Fa-f]+)", r.stdout + r.stderr):
        fetch_swizzle[int(m.group(1))] = int(m.group(3), 16) & 0xFFF
    source = io.open(hlsl, encoding="utf-8").read()
    # Fetches that do not read the vertex's own record, as the translator notes them.
    fetch_divisor = {int(a): int(n) for a, n in re.findall(r"// vertex fetch (\d+): vertex number / (\d+)", source)}
    # Which samplers the shader reads: each has a "#define <name>_Texture2D
    # DescriptorIndex ... SharedConstants + <4 * sampler>" (3D at + 64, cube at
    # + 128), and the body names the ones it samples.
    sampler_of = {}
    for m in re.finditer(r"^#define (\w+?)_(?:Texture2D|Texture3D|TextureCube)DescriptorIndex .*SharedConstants \+ (\d+)\)",
                         source, re.M):
        sampler_of[m.group(1)] = (int(m.group(2)) % 64) // 4
    body = "\n".join(line for line in source.splitlines() if not line.startswith("#define"))
    used = set(re.findall(r"\b(\w+?)_(?:Texture2D|Texture3D|TextureCube)DescriptorIndex\b", body))
    samplers = None
    if all(name in sampler_of for name in used):
        samplers = 0
        for name in used:
            samplers |= 1 << sampler_of[name]
    # How far the shader reads its float constants, in blocks of four
    # registers: the end of the last constant its table declares
    # ("float4 name[N] : packoffset(cR)"). Not known (None) when the body picks
    # a register by a computed index (a0), which can reach any of the 256.
    const_blocks = None
    if not re.search(r"\([^()]*\ba0\b[^()]*\)", body):
        block = re.search(r"cbuffer (?:Vertex|Pixel)ShaderConstants[^{]*\{(.*?)\}", source, re.S)
        end = 0
        if block:
            for m in re.finditer(r"\b\w+\s+\w+(?:\[(\d+)\])?\s*:\s*packoffset\(c(\d+)", block.group(1)):
                end = max(end, int(m.group(2)) + int(m.group(1) or 1))
        if end <= 256:
            const_blocks = (end + 3) // 4
    variants = []
    for value in submasks(mask):
        vsrc = os.path.join(work, "spec%d.hlsl" % value)
        io.open(vsrc, "w", newline="\n", encoding="utf-8").write(
            source + "\nuint g_SpecConstants() { return %d; }\n" % value)
        obj = os.path.join(work, "spec%d.dxil" % value)
        r = subprocess.run([DXC, "-T", "vs_6_0" if is_vs else "ps_6_0", "-E", "main", "-HV", "2021",
                            "-all-resources-bound", "-Fo", obj, vsrc], capture_output=True, text=True)
        if r.returncode != 0 or not os.path.exists(obj):
            raise Failed("%s: dxc failed at spec %d: %s" % (fn, value, (r.stdout + r.stderr)[-400:]))
        blob = open(obj, "rb").read()
        if blob[:4] != b"DXBC" or not any(blob[4:20]):
            raise Failed("%s: spec %d is not a signed DXIL container" % (fn, value))
        variants.append((value, blob))

    elems = []
    if is_vs:
        for usage, index, address in vertex_elements(container):
            elems.append((usage, index, address, fetch_swizzle.get(address, 0xFFFF), fetch_divisor.get(address, 1)))
    return dict(name=name, hash=fnv1a(container), vs=is_vs, mask=mask, spirv=spirv, variants=variants, elems=elems,
                samplers=samplers, const_blocks=const_blocks, numbered=is_vs and " : VERTEXNUMBER," in source)


names = sorted(f for f in os.listdir(SHADERS) if f.endswith(".bin"))
if only is not None:
    names = [f for f in names if any(h in f.lower() for h in only)]
os.makedirs(SCRATCH, exist_ok=True)


def guarded(fn):
    try:
        return one(fn)
    except Failed as e:
        return str(e)
    except Exception as e:  # a tool crashed or wrote something unexpected
        return "%s: %r" % (fn, e)


with ThreadPoolExecutor(max(2, (os.cpu_count() or 4) - 2)) as pool:
    results = list(pool.map(guarded, names))
good = [r for r in results if isinstance(r, dict)]
bad = [r for r in results if not isinstance(r, dict)]
for line in bad[:20]:
    print("FAILED", line)

entries, variants, elements, data = [], [], [], bytearray()
ENTRY, VARIANT, ELEMENT, HEADER = 40, 12, 8, 32
n_var = sum(len(g["variants"]) for g in good)
n_el = sum(len(g["elems"]) for g in good)
data_start = HEADER + ENTRY * len(good) + VARIANT * n_var + ELEMENT * n_el


def put(blob):
    off = data_start + len(data)
    data.extend(blob)
    while len(data) % 4:
        data.append(0)
    return off


for g in sorted(good, key=lambda g: g["hash"]):
    first_var, first_el = len(variants), len(elements)
    spirv_off = put(g["spirv"])
    for value, blob in g["variants"]:
        variants.append(struct.pack("<III", value, put(blob), len(blob)))
    for usage, index, address, swizzle, divisor in g["elems"]:
        elements.append(struct.pack("<BBHHH", usage, index, address, swizzle, divisor))
    flags = (1 if g["vs"] else 0) | (0 if g["samplers"] is None else 2 | (g["samplers"] << 8))
    if g["numbered"]:
        flags |= 16
    if g["const_blocks"] is not None:
        flags |= 4 | (g["const_blocks"] << 24)
    entries.append(struct.pack("<QIIIIIIII", g["hash"], flags, g["mask"], spirv_off, len(g["spirv"]),
                               first_var, len(g["variants"]), first_el, len(g["elems"])))

with open(OUT, "wb") as f:
    f.write(struct.pack("<4sIIIIIII", b"RLSC", 2, len(entries), len(variants), len(elements), 0, 0, 0))
    for part in (entries, variants, elements):
        f.write(b"".join(part))
    f.write(data)

print("%d shaders (%d vertex, %d pixel), %d DXIL variants, %d failed -> %s (%.1f MB)" % (
    len(good), sum(g["vs"] for g in good), sum(not g["vs"] for g in good), len(variants), len(bad), OUT,
    os.path.getsize(OUT) / 1e6))
print("samplers read: known for %d of %d; most in one shader: %d" % (
    sum(1 for g in good if g["samplers"] is not None), len(good),
    max([bin(g["samplers"] or 0).count("1") for g in good] or [0])))
known = [g["const_blocks"] for g in good if g["const_blocks"] is not None]
print("float constants read: known for %d of %d; on average %.0f registers of 256" % (
    len(known), len(good), 4.0 * sum(known) / max(1, len(known))))
sys.exit(1 if bad else 0)
