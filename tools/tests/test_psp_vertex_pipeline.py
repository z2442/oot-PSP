#!/usr/bin/env python3
"""Interpret actual PSP transform/clip assembly to check the 64-byte vertex ABI.

This small instruction interpreter checks memory traffic, normals, branches and
interpolation. PSPSDK checks instruction encoding; GE output still needs a PSP.
"""
from pathlib import Path
import math
import random
import re
import struct

ROOT = Path(__file__).resolve().parents[2] / "src/port/psp/gfx"


def bits(value):
    return struct.unpack("<I", struct.pack("<f", value))[0]


def floating(value):
    return struct.unpack("<f", struct.pack("<I", value & 0xffffffff))[0]


def signed(value):
    return (value & 0x7fffffff) - (value & 0x80000000)


class Machine:
    def __init__(self):
        self.memory = bytearray(0x10000)
        self.reg = {"$zero": 0, "$ra": 0xffffffff}
        self.vfpu = {}
        self.fpu = {}
        self.condition = False
        self.matrix_loads = 0

    def store(self, address, fmt, *values):
        struct.pack_into("<" + fmt, self.memory, address, *values)

    def load(self, address, fmt):
        return struct.unpack_from("<" + fmt, self.memory, address)

    def keys(self, name, count):
        bank, col, row = map(int, name[1:])
        if name[0] == "R":
            return [(bank, col + i, row) for i in range(count)]
        assert name[0] in "SC"
        return [(bank, col, row + i) for i in range(count)]

    def vector(self, name, count):
        return [floating(self.vfpu[key]) for key in self.keys(name, count)]

    def put_vector(self, name, values):
        for key, value in zip(self.keys(name, len(values)), values):
            self.vfpu[key] = bits(value)

    def execute(self, name, arguments, program=None):
        text = (ROOT / name).read_text() if program is None else program
        definitions = dict(re.findall(r"^#define\s+(\w+)\s+(\S+)", text, re.M))
        code = []
        labels = {}
        for line in re.sub(r"/\*.*?\*/", "", text, flags=re.S).splitlines():
            line = line.strip()
            if not line or line[0] in ".#" and not line.endswith(":"):
                continue
            if line.endswith(":"):
                labels[line[:-1]] = len(code)
            else:
                code.append(line)
        for i, value in enumerate(arguments):
            self.reg[f"$a{i}"] = value

        def immediate(value):
            return int(definitions.get(value, value), 0)

        def instruction(line):
            if line == "nop":
                return None
            op, operand = line.split(None, 1)
            args = [a.strip() for a in operand.split(",")]
            base = op.split(".")[0]
            if op in ("b", "beq", "bne", "bvt", "jr"):
                if op == "jr":
                    return -1
                take = op == "b" or op == "bvt" and self.condition
                if op in ("beq", "bne"):
                    take = (self.reg[args[0]] == self.reg[args[1]]) == (op == "beq")
                return labels[args[-1]] if take else None
            if op in ("lb", "lbu", "lh", "lw", "sb", "sw", "lv.q", "lv.s", "sv.q", "sv.s"):
                offset, register = re.fullmatch(r"(\w+)\((\$\w+)\)", args[1]).groups()
                address = self.reg[register] + immediate(offset)
                if op.startswith(("lv.", "sv.")):
                    assert address % (16 if op.endswith("q") else 4) == 0
                    if op.startswith("lv.") and register in ("$t8", "$t9"):
                        self.matrix_loads += 1
                    count = 4 if op.endswith("q") else 1
                    for i, key in enumerate(self.keys(args[0], count)):
                        if op.startswith("lv"):
                            self.vfpu[key] = self.load(address + 4*i, "I")[0]
                        else:
                            self.store(address + 4*i, "I", self.vfpu[key])
                elif op in ("sb", "sw"):
                    self.store(address, "B" if op == "sb" else "I", self.reg[args[0]] & (255 if op == "sb" else 0xffffffff))
                else:
                    self.reg[args[0]] = self.load(address, {"lb": "b", "lbu": "B", "lh": "h", "lw": "I"}[op])[0] & 0xffffffff
            elif op in ("li", "or", "addu", "addiu", "sll", "srl", "andi"):
                if op == "li":
                    value = immediate(args[1])
                else:
                    a = self.reg[args[1]]
                    b = self.reg[args[2]] if op in ("or", "addu") else immediate(args[2])
                    value = {"or": lambda: a | b, "addu": lambda: a+b, "addiu": lambda: a+b,
                             "sll": lambda: a << b, "srl": lambda: a >> b, "andi": lambda: a & b}[op]()
                self.reg[args[0]] = value & 0xffffffff
            elif op in ("mtv", "mfv", "mtc1", "mfc1"):
                if op == "mtv": self.vfpu[self.keys(args[1], 1)[0]] = self.reg[args[0]]
                if op == "mfv": self.reg[args[0]] = self.vfpu[self.keys(args[1], 1)[0]]
                if op == "mtc1": self.fpu[args[1]] = self.reg[args[0]]
                if op == "mfc1": self.reg[args[0]] = self.fpu[args[1]]
            elif op in ("cvt.s.w", "trunc.w.s", "sub.s", "mul.s", "add.s"):
                a = floating(self.fpu[args[1]])
                if op == "cvt.s.w": value = bits(signed(self.fpu[args[1]]))
                elif op == "trunc.w.s": value = math.trunc(a) & 0xffffffff
                else:
                    b = floating(self.fpu[args[2]])
                    value = bits({"sub.s": lambda: a-b, "mul.s": lambda: a*b, "add.s": lambda: a+b}[op]())
                self.fpu[args[0]] = value
            elif base.startswith("v"):
                count = {"s": 1, "p": 2, "t": 3, "q": 4}[op.split(".")[1]]
                if base == "vi2f":
                    self.put_vector(args[0], [signed(self.vfpu[k]) / 2**immediate(args[2]) for k in self.keys(args[1], count)])
                elif base == "vf2iz":
                    for key, value in zip(self.keys(args[0], count), self.vector(args[1], count)):
                        self.vfpu[key] = math.trunc(value * 2**immediate(args[2])) & 0xffffffff
                elif base == "vmov":
                    values = [self.vfpu[k] for k in self.keys(args[1], count)]
                    for key, value in zip(self.keys(args[0], count), values): self.vfpu[key] = value
                elif base in ("vzero", "vone"):
                    self.put_vector(args[0], [float(base == "vone")] * count)
                elif base == "vcmp":
                    a, b = self.vector(args[1], 1)[0], self.vector(args[2], 1)[0]
                    self.condition = {"GT": a > b, "LE": a <= b}[args[0]]
                elif base == "vdot":
                    self.put_vector(args[0], [sum(a*b for a, b in zip(self.vector(args[1], count), self.vector(args[2], count)))])
                elif base == "vrcp":
                    self.put_vector(args[0], [1 / value for value in self.vector(args[1], count)])
                else:
                    a = self.vector(args[1], count)
                    b = self.vector(args[2], 1)*count if base == "vscl" else self.vector(args[2], count)
                    operations = {"vsub": lambda x,y: x-y, "vadd": lambda x,y: x+y,
                                  "vmul": lambda x,y: x*y, "vscl": lambda x,y: x*y,
                                  "vmax": max, "vmin": min}
                    self.put_vector(args[0], [operations[base](x,y) for x, y in zip(a,b)])
            else:
                raise AssertionError(line)
            return None

        pc = 0
        steps = 0
        while 0 <= pc < len(code):
            steps += 1
            assert steps < 100000
            line = code[pc]
            target = instruction(line)
            if line.split()[0] in ("b", "beq", "bne", "bvt", "jr"):
                instruction(code[pc+1])
                pc = target if target is not None else pc+2
            else:
                pc += 1


rng = random.Random(404)
for lighting in (0, 1):
    for count in (1, 3, 64):
        m = Machine()
        model = [rng.uniform(-2, 2) for _ in range(16)]
        projection = [float(i % 5 == 0) for i in range(16)]
        model[3] = model[7] = model[11] = 0
        model[15] = 1
        m.store(0x4000, "16f", *model)
        m.store(0x4100, "16f", *projection)
        m.store(0x3000, "IIffII", 0x4000, 0x4100, 32, 64, 1, lighting)
        inputs = []
        for i in range(count):
            position = [rng.randrange(-20, 20) for _ in range(3)]
            normal = [rng.randrange(-128, 128) for _ in range(3)]
            inputs.append((position, normal))
            m.store(0x2000 + i*16, "hhhHhhbbbB", *position, 0, 0, 0, *normal, 37+i)
        m.execute("gfx_transform_vfpu.s", (0x1000, 0x2000, count, 0x3000))
        for i, (position, normal) in enumerate(inputs):
            actual = m.load(0x1000+i*64, "16f")
            expected = [sum(position[k]*model[k*4+j] for k in range(3)) + model[12+j] for j in range(4)]
            for j in range(4): assert abs(actual[j]-expected[j]) < 0.0001
            for j in range(3):
                expected_normal = sum(normal[k]*model[k*4+j] for k in range(3)) if lighting else 0
                assert abs(actual[12+j]-expected_normal) < 0.0001
            assert m.load(0x1000+i*64+43, "B")[0] == 37+i
            assert abs(m.load(0x1000+i*64+45, "B")[0] - max(0, min(255, int(expected[2]*32+64)))) <= 1

# Compare the new row-loaded matrix views and triple conversion with the old
# scalar column-loader, preserving its operation order. Exercise both matrices'
# word-aligned offsets, general projections, signed coordinate extremes, fog,
# lighting, zero-length calls and the largest RSP vertex batch.
transform = (ROOT / "gfx_transform_vfpu.s").read_text()
matrix_start = transform.index("\t/* Matrices are normally")
matrix_end = transform.index("\n\tbeq     $t7, $zero, .Ltransform_vertex", matrix_start)
scalar_loads = "".join(f"\tlv.s S{bank}{col}{row}, {row*16+col*4}({base})\n"
                       for bank, base in ((0, "$t8"), (1, "$t9"))
                       for col in range(4) for row in range(4))
reference_transform = transform[:matrix_start] + scalar_loads + transform[matrix_end:]
for bank in range(2):
    for col in range(4):
        reference_transform = reference_transform.replace(f"R{bank}0{col},", f"C{bank}{col}0,")
reference_transform = reference_transform.replace("vi2f.t  C200, C200, 0",
    "vi2f.s S200, S200, 0\n\tvi2f.s S201, S201, 0\n\tvi2f.s S202, S202, 0")
transform_cases = 0
for model_offset in (0, 4, 8, 12):
    for projection_offset in (0, 4, 8, 12):
        for fog in (0, 1):
            for lighting in (0, 1):
                for count in (0, 1, 3, 64):
                    m = Machine()
                    model_address, projection_address = 0x4000+model_offset, 0x4100+projection_offset
                    m.store(model_address, "16f", *(rng.uniform(-2, 2) for _ in range(16)))
                    m.store(projection_address, "16f", *(rng.uniform(-2, 2) for _ in range(16)))
                    m.store(0x3000, "IIffII", model_address, projection_address, 32, 64, fog, lighting)
                    m.memory[0x1000:0x2000] = bytes([0xcc])*0x1000
                    for i in range(count):
                        m.store(0x2000+i*16, "hhhHhhbbbB", *(rng.randrange(-32768, 32768) for _ in range(3)),
                            0, 0, 0, *(rng.randrange(-128, 128) for _ in range(3)), rng.randrange(256))
                    original = Machine()
                    original.memory[:] = m.memory
                    args = (0x1000, 0x2000, count, 0x3000)
                    m.execute("gfx_transform_vfpu.s", args, transform)
                    original.execute("gfx_transform_vfpu.s", args, reference_transform)
                    assert m.memory == original.memory
                    expected_loads = 0 if count == 0 else 8 if model_offset == projection_offset == 0 else 32
                    assert m.matrix_loads == expected_loads
                    assert original.matrix_loads == (32 if count else 0)
                    transform_cases += 1

# Clip a triangle against a plane: intersections must carry interpolated normals,
# RGBA, UV and fog independently, with a bit-exact integer lighting snapshot.
for trial in range(100):
    m = Machine()
    vertices = []
    for i, x in enumerate((2, -0.5, -0.5)):
        vertex = [x, -0.5 if i != 2 else 0.5, 0, 1]
        normal = [rng.uniform(-2, 2) for _ in range(3)]
        rgba = [rng.randrange(256) for _ in range(4)]
        fog = rng.randrange(256)
        uv = [rng.uniform(-10, 10) for _ in range(2)]
        m.store(0x7000 + 64*i, "10f4BBBH3fI", *vertex, *vertex, *uv, *rgba, 0, fog, 0, *normal, 17)
        vertices.append((vertex, uv, rgba, fog, normal))
    m.store(0x9000, "4f", 1, 0, 0, -1)
    m.execute("gfx_clip_vfpu.s", (0x8000, 0x7000, 0x9000, 3))
    assert m.reg["$v0"] == 4
    a, b, c = vertices
    # Assembly traverses edges a->b, b->c, c->a, emitting intersections first.
    for i, (left, right, factor) in enumerate(((a,b,0.4),(b,b,0),(c,c,0),(c,a,0.6))):
        out = 0x8000 + 64*i
        normal = m.load(out+48, "3f")
        for j in range(3): assert abs(normal[j] - (left[4][j] + (right[4][j]-left[4][j])*factor)) < 0.00001
        rgba = m.load(out+40, "4B")
        for j in range(4): assert abs(rgba[j] - int(left[2][j]+(right[2][j]-left[2][j])*factor)) <= 1
        assert abs(m.load(out+45, "B")[0] - int(left[3]+(right[3]-left[3])*factor)) <= 1
        assert m.load(out+60, "I")[0] == 17

# The Media Engine has no VFPU: gfx_fast3d.c carries scalar transcriptions of
# both routines. Run them on the same inputs as the interpreted assembly.
import ctypes
import os
import subprocess
import tempfile

fast3d = (ROOT / "gfx_fast3d.c").read_text()


def c_function(name):
    match = re.search(r"^static (?:inline )?[^\n]*\b" + name + r"\(", fast3d, re.M)
    start = match.start()
    return fast3d[start:fast3d.index("\n}", fast3d.index("{", start)) + 2] + "\n"


scalar_source = r"""
#include <stdint.h>
#include <string.h>
struct RGBA { uint8_t r, g, b, a; };
struct LoadedVertex {
    float x, y, z, w; float _x, _y, _z, _w; float u, v; struct RGBA color;
    uint8_t clip_rej; uint8_t fog_alpha; uint16_t decal_lifted; float normal[3]; uint32_t lighting;
} __attribute__((packed, aligned(16)));
typedef char size_check[sizeof(struct LoadedVertex) == 64 ? 1 : -1];
typedef struct { struct { int16_t ob[3]; uint16_t flag; int16_t tc[2]; uint8_t cn[4]; } v; } Vtx;
struct GfxVfpuTransformState {
    const float (*model)[4]; const float (*projection)[4]; float fog_mul; float fog_offset;
    uint32_t fog_enabled; uint32_t lighting_enabled;
};
""" + "".join(c_function(name) for name in ("gfx_transform_vertices_scalar", "gfx_clip_lerp_byte",
                                            "gfx_clip_intersect_scalar", "gfx_clip_to_hyperplane_scalar")) + r"""
void transform(void* dest, const void* source, uint32_t count, const float* model, const float* projection,
               float fogMul, float fogOffset, uint32_t fog, uint32_t lighting) {
    struct GfxVfpuTransformState state = { (const float (*)[4])model, (const float (*)[4])projection,
                                            fogMul, fogOffset, fog, lighting };
    gfx_transform_vertices_scalar(dest, source, count, &state);
}
uint32_t clip(void* dest, const void* source, const float* plane, uint32_t count) {
    return gfx_clip_to_hyperplane_scalar(dest, source, plane, count);
}
"""


# Exercise the ME world path against the general scalar transform, including
# load-time state, negative UVs, all six clip bits, fog and signed normals.
scalar_source += r"""
#include <assert.h>
#define GFX_DL_HANDLER
typedef __typeof__(((Vtx*)0)->v) Vtx_t;
static struct { struct { uint16_t s, t; } texture_scaling_factor; } rsp;
""" + "\n".join(re.findall(r"^#define [XYZ]_(?:NEG|POS).*", fast3d, re.M)) + "\n" + c_function("gfx_me_world_vertices") + r"""
void check_world(const Vtx* src, uint32_t count, float m[4][4], const float p[4][4],
                 float mul, float offset) {
    struct LoadedVertex ref[64] = {0}, actual[64] = {0};
    m[0][3] = m[1][3] = m[2][3] = 0;
    m[3][3] = 1;
    struct GfxVfpuTransformState state = { m, p, mul, offset, 1, 1 };
    rsp.texture_scaling_factor.s = 0xffff;
    rsp.texture_scaling_factor.t = 0x4567;
    gfx_transform_vertices_scalar(ref, src, count, &state);
    gfx_me_world_vertices(actual, src, count, &state, 17);
    for (unsigned i = 0; i < count; i++) {
        struct LoadedVertex *v = ref + i;
        v->w = v->_w;
        v->u = (int16_t)((src[i].v.tc[0] * 0xffff) >> 16);
        v->v = (int16_t)((src[i].v.tc[1] * 0x4567) >> 16);
        v->color.r = v->color.g = v->color.b = 255;
        v->lighting = 17;
        if (v->_x < -v->w) v->clip_rej |= X_POS;
        if (v->_x > v->w) v->clip_rej |= X_NEG;
        if (v->_y < -v->w) v->clip_rej |= Y_POS;
        if (v->_y > v->w) v->clip_rej |= Y_NEG;
        if (v->_z < -v->w) v->clip_rej |= Z_POS;
        if (v->_z > v->w) v->clip_rej |= Z_NEG;
    }
    assert(!memcmp(actual, ref, sizeof(ref)));
}
"""


def close(a, b):
    return abs(a - b) <= 1e-4 * max(1.0, abs(a), abs(b)) or (math.isnan(a) and math.isnan(b))


with tempfile.TemporaryDirectory(prefix="oot-me-scalar-") as directory:
    source_path = Path(directory) / "scalar.c"
    library_path = Path(directory) / "scalar.so"
    source_path.write_text(scalar_source)
    subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-function", "-shared", "-fPIC", str(source_path), "-o", str(library_path)],
                   check=True)
    scalar = ctypes.CDLL(str(library_path))
    scalar.transform.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_uint32, ctypes.c_void_p,
                                 ctypes.c_void_p, ctypes.c_float, ctypes.c_float, ctypes.c_uint32,
                                 ctypes.c_uint32]
    scalar.clip.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_uint32]
    scalar.clip.restype = ctypes.c_uint32

    def buffer(data):
        raw = (ctypes.c_uint8 * len(data)).from_buffer_copy(bytes(data))
        return raw, ctypes.addressof(raw)

    def compare_vertices(expected, actual, count, byte_slack, label):
        for i in range(count):
            e = expected[i*64:(i+1)*64]
            a = actual[i*64:(i+1)*64]
            for offset in (0, 4, 8, 12, 16, 20, 24, 28, 32, 36, 48, 52, 56):
                fe, fa = struct.unpack_from("<f", e, offset)[0], struct.unpack_from("<f", a, offset)[0]
                assert close(fe, fa), (label, i, offset, fe, fa)
            for offset in (40, 41, 42, 43, 45):
                assert abs(e[offset] - a[offset]) <= byte_slack, (label, i, offset, e[offset], a[offset])
            for offset in (44, 46, 47, 60, 61, 62, 63):
                assert e[offset] == a[offset], (label, i, offset, e[offset], a[offset])

    world_rng = random.Random(406)
    scalar.check_world.argtypes = [ctypes.c_void_p, ctypes.c_uint32, ctypes.c_void_p, ctypes.c_void_p,
                                   ctypes.c_float, ctypes.c_float]
    scalar.check_world.restype = None
    scalar_transforms = 0
    for fog in (0, 1):
        for lighting in (0, 1):
            for count in (0, 1, 5, 64, 32, 31):
                m = Machine()
                model = [rng.uniform(-2, 2) for _ in range(16)]
                if count in (32, 31):
                    model = [float(i % 5 == 0) for i in range(16)]
                    if count == 31:
                        model[14] = 2.0  # Translation changes position but leaves normals intact.
                projection = [rng.uniform(-2, 2) for _ in range(16)]
                fog_mul, fog_offset = rng.uniform(-300, 300), rng.uniform(-300, 300)
                m.store(0x4000, "16f", *model)
                m.store(0x4100, "16f", *projection)
                m.store(0x3000, "IIffII", 0x4000, 0x4100, fog_mul, fog_offset, fog, lighting)
                m.memory[0x1000:0x2000] = bytes(rng.randrange(256) for _ in range(0x1000))
                for i in range(count):
                    m.store(0x2000+i*16, "hhhHhhbbbB", *(rng.randrange(-32768, 32768) for _ in range(3)),
                            0, 0, 0, *(rng.randrange(-128, 128) for _ in range(3)), rng.randrange(256))
                before = bytes(m.memory[0x1000:0x2000])
                source = bytes(m.memory[0x2000:0x3000])
                m.execute("gfx_transform_vfpu.s", (0x1000, 0x2000, count, 0x3000))
                dest, dest_address = buffer(before)
                src, src_address = buffer(source)
                mat, mat_address = buffer(struct.pack("<16f", *model))
                proj, proj_address = buffer(struct.pack("<16f", *projection))
                fog_mul32, fog_offset32 = struct.unpack("<2f", struct.pack("<2f", fog_mul, fog_offset))
                scalar.transform(dest_address, src_address, count, mat_address, proj_address,
                                 fog_mul32, fog_offset32, fog, lighting)
                compare_vertices(bytes(m.memory[0x1000:0x2000]), bytes(dest), count, 1, "transform")
                assert bytes(dest)[count*64:] == before[count*64:]
                scalar_transforms += count
                world, world_addr = buffer(bytes(world_rng.randrange(256) for _ in range(count * 16 + 16)))
                scalar.check_world(world_addr, count, mat_address, proj_address, fog_mul32, fog_offset32)

    scalar_clips = 0
    for trial in range(400):
        m = Machine()
        count = rng.choice((3, 4, 5, 6))
        for i in range(count):
            position = [rng.uniform(-3, 3) for _ in range(3)] + [rng.uniform(0.1, 3)]
            clip_position = [rng.uniform(-3, 3) for _ in range(3)] + [rng.uniform(0.1, 3)]
            m.store(0x7000 + 64*i, "10f4BBBH3fI", *position, *clip_position,
                    *(rng.uniform(-10, 10) for _ in range(2)), *(rng.randrange(256) for _ in range(4)),
                    rng.randrange(256), rng.randrange(256), rng.randrange(65536),
                    *(rng.uniform(-2, 2) for _ in range(3)), rng.randrange(1 << 32))
        plane = [rng.uniform(-1, 1) for _ in range(3)] + [rng.uniform(-2, 0.5)]
        m.store(0x9000, "4f", *plane)
        m.memory[0x8000:0x8000+64*12] = bytes(rng.randrange(256) for _ in range(64*12))
        before = bytes(m.memory[0x8000:0x8000+64*12])
        source = bytes(m.memory[0x7000:0x7000+64*count])
        m.execute("gfx_clip_vfpu.s", (0x8000, 0x7000, 0x9000, count))
        expected_count = m.reg["$v0"]
        dest, dest_address = buffer(before)
        src, src_address = buffer(source)
        plane_buffer, plane_address = buffer(struct.pack("<4f", *plane))
        assert scalar.clip(dest_address, src_address, plane_address, count) == expected_count
        compare_vertices(bytes(m.memory[0x8000:0x8000+64*12]), bytes(dest), expected_count, 1, "clip")
        scalar_clips += 1

print(f"ME affine path: {scalar_transforms} lit and fogged vertices match scalar output byte for byte")
print(f"ME scalar paths: {scalar_transforms} transformed vertices and {scalar_clips} clipped polygons match the VFPU assembly")
print("PSP vertex assembly: limb normals, 64-byte stride, alpha/fog and 100 clipped triangles passed")
print(f"Vertex transform: {transform_cases} exact scalar-reference comparisons passed; aligned matrix load instructions 32 -> 8")
