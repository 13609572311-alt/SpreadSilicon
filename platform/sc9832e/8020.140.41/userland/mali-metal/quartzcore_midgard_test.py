# SPDX-License-Identifier: MIT

import os
from pathlib import Path
import re
import struct
import subprocess
import sys


def trace_draw(fixture, shim, metallib, textured, pipeline=None):
    env = {
        **os.environ,
        "LD_PRELOAD": shim,
        "PAN_GPU_ID": "820",
        "PAN_MESA_DEBUG": "trace" if textured else "trace,dump",
        "PANDECODE_DUMP_FILE": "stderr",
        "MESA_SHADER_CACHE_DISABLE": "true",
        "MIDGARD_MESA_DEBUG": "",
        "RWA_SOFTWARE": "false",
        "AIR_FC_SET": "",
        "AIR_FC_FILL": "1" if textured else "0",
    }
    args = [fixture, metallib]
    if pipeline is not None:
        args += list(map(str, pipeline[1]))
        env["AIR_FC_SET"] = pipeline[0]
        env["AIR_FC_FILL"] = "0"
    run = subprocess.run(args, env=env, capture_output=True, text=True)
    if run.returncode:
        raise RuntimeError(run.stderr + run.stdout)
    return run.stderr


def pipeline_fixture(path):
    data = memoryview(path.read_bytes())

    def integer(data):
        return int.from_bytes(data, "little")

    def object_at(data, index):
        offset = struct.unpack_from("<I", data, 4 * (index + 1))[0]
        return data[offset:]

    def name(data):
        length = next(i for i, byte in enumerate(data) if byte == 0)
        return bytes(data[:length]).decode()

    def properties(data):
        result = {}
        cursor = 1
        for _ in range(data[0]):
            key, size = data[cursor:cursor + 2]
            cursor += 2
            result[key] = data[cursor:cursor + size]
            cursor += size
        return result

    def descriptors(name_slot, descriptor_slot):
        names = object_at(data, name_slot)
        blobs = object_at(data, descriptor_slot)
        for i in range(integer(names[:4])):
            record = object_at(names, i)
            yield name(object_at(record, 1)), object_at(blobs, integer(object_at(record, 0)[:4]))

    def reference(data, key):
        return data[integer(properties(data)[key]):]

    def records(data):
        for i in range(integer(data[:4])):
            yield properties(object_at(data, i))

    render = dict(descriptors(3, 7))["PBGRABsovXbm_TcimA2Xhf_Ialp"]
    functions = dict(descriptors(1, 5))
    constants = {}
    for slot, entry in ((1, "fixed_vert_lph_spc"), (2, "fixed_frag_lph_cph")):
        function = functions[name(object_at(reference(render, slot), 0))]
        assert name(object_at(reference(function, 0), 0)) == entry
        table = reference(function, 1)
        for i in range(integer(table[:4])):
            record = object_at(table, i)
            key = name(reference(record, 1))
            value = properties(record)[3]
            assert key not in constants or constants[key] == integer(value)
            constants[key] = integer(value)

    assert constants["fc_texcoord_count0"] == 1
    assert constants["fc_has_image_0A"] == 1
    vertex = reference(render, 3)
    attrs = [tuple(integer(item.get(key, b"")) for key in (0, 1, 2, 3))
             for item in records(reference(vertex, 0))]
    stream_indices = {attr[3] for attr in attrs}
    assert len(stream_indices) == 1
    stream, = stream_indices
    stride, = {integer(record[3]) for record in records(reference(vertex, 1))
               if integer(record.get(0, b"")) == stream}
    colors = list(records(reference(render, 8)))
    assert len(colors) == 2
    first, second = colors
    assert integer(first[2]) == 1 and integer(second[9]) == 0
    arguments = [integer(first[1]), integer(second[1]), integer(first[4]),
                 integer(first[7]), stream, stride, len(attrs)]
    arguments += [value for attr in attrs for value in attr]
    return ",".join(f"{key}={value}" for key, value in constants.items()), arguments


def check_byte_extension(shader, address):
    load = re.search(rf"^LD\.u8 (R\d+)\.([x~]{{4}}), .*{address}$", shader, re.M)
    assert load, f"Missing byte load at {address}"
    reg, mask = load.groups()
    byte = "xeim"[mask.index("x")]
    extension = re.search(
        rf"\.MOV\.i16 ([A-Z0-9]+\.[a-z]+), [^\n]*\b{reg}\.{byte}\.sext",
        shader[load.end():],
    )
    assert extension, f"Byte load at {address} must extend {reg}.{byte}"
    return extension[1]


def dump_rows(trace):
    rows = {}
    for line in trace.splitlines():
        header = re.match(r"^Buffer: \S+ gpu ([\da-f]+)$", line)
        if header:
            base = int(header[1], 16)
        row = re.match(r"^([\dA-F]+)  ((?:[\dA-F]{2} ){16})$", line)
        if row:
            rows[base + int(row[1], 16)] = bytes.fromhex(row[2])
    return rows


def field(block, name):
    match = re.search(rf"^ +{name}: (0x[\da-f]+|\d+)$", block, re.M)
    assert match, f"Missing {name}"
    return int(match[1], 0)


def main():
    metallib = os.environ.get("QUARTZCORE_METALLIB")
    if not metallib:
        return 77
    fixture, shim = sys.argv[1:]
    trace = trace_draw(fixture, shim, metallib, textured=False)
    vertex = trace.split("Type: Vertex", 1)[1].split("Type: Tiler", 1)[0]
    tiler = trace.split("Type: Tiler", 1)[1].split("Buffer:", 1)[0]
    extended = re.escape(check_byte_extension(vertex, r"AL0\.u64\.x \+ 0x2"))
    for value in (0, 1, 2):
        op = "eq" if value == 2 else "ne"
        assert re.search(rf"CMP\.{op}\.i32 .*, {extended}\.sext, #{value}$", vertex, re.M)
    check_byte_extension(vertex, r"PC_SP\.u64\.z \+ 0x50")
    check_byte_extension(tiler, r"PC_SP\.u64\.z \+ 0x23")
    for offset in (0x1, 0x8, 0x50, 0x53):
        assert re.search(rf"^ST\.u8 .*, PC_SP\.u64\.z \+ 0x{offset:X}$", vertex, re.M)
    assert re.search(r"^ST\.128 .*, PC_SP\.u64\.z \+ 0x10$", vertex, re.M)
    assert re.search(r"^ST\.32 .*, PC_SP\.u64\.z \+ 0x9C$", vertex, re.M)
    assert re.search(r"^LD\.64 .*AL0\.u32", vertex, re.M)

    assert field(vertex, "TLS Size") == 4
    assert field(vertex, "TLS Initial Stack Pointer Offset") == 0
    tls_base = field(vertex, "TLS Base Pointer")
    assert tls_base and tls_base & 0xFFF == 0
    assert field(vertex, "WLS Instances") == 1 << 31
    assert field(vertex, "WLS Base Pointer") == 0
    assert field(vertex, "Thread Storage") & ~0x3F == field(tiler, "Thread Storage") & ~0x3F

    rows = dump_rows(trace)
    uniforms = field(vertex, "Push uniforms")
    config, vertices, mvp = (struct.unpack_from("<Q", rows[uniforms + i * 16])[0]
                             for i in (1, 2, 3))
    assert rows[config][:5] == bytes([1, 0, 0, 0, 0])
    assert vertices - config == 1488
    assert mvp - config == 1008
    for corner, position in enumerate(((152, 192), (216, 192), (216, 256), (152, 256))):
        assert struct.unpack("<4f", rows[vertices + corner * 48]) == (*position, 0, 1)
    matrix = struct.unpack("<16f", b"".join(rows[mvp + i * 16] for i in range(4)))
    assert abs(matrix[0] * 368 - 2) < 1e-6
    assert abs(matrix[5] * 448 + 2) < 1e-6
    assert matrix[12:] == (-1, 1, 0, 1)
    assert struct.unpack_from("<6H", rows[field(tiler, "Indices")]) == (0, 1, 2, 2, 3, 0)

    textured = trace_draw(fixture, shim, metallib, textured=True).split("Type: Tiler", 1)[1]
    assert re.search(r"^TEX\.2d[^\n]*\.f16, texture3,", textured, re.M)
    assert re.search(r"^LD\.u16 .*AL0\.u64", textured, re.M)
    assert field(textured, "Texture count") == 14
    special = pipeline_fixture(Path(metallib).with_name("default.pipelinelib") / "pipelines.desc")
    specialized = trace_draw(fixture, shim, metallib, textured=True, pipeline=special)
    vertex, tiler = specialized.rsplit("Type: Vertex", 1)[1].split("Type: Tiler", 1)
    assert re.search(r"^TEX\.2d[^\n]*\.f16, texture3, fsampler0,", tiler, re.M)
    assert field(tiler, "Texture count") == 4
    attributes = re.findall(r"Attribute:\n  Buffer index: (\d+)\n[^\n]*\n[^\n]*\n  Offset: (\d+)", vertex)
    assert attributes[:5] == [("0", "16"), ("1", "0"), ("0", "32"), ("0", "40"), ("0", "48")]
    assert "Stride: 48" in vertex and "Stride: 0" in vertex
    assert re.search(r"^LD_ATTR\.[^\n]*\+ 0x2,", vertex, re.M) and "LD.128" in vertex
    sampler = tiler.split("Sampler 0:", 1)[1].split("Sampler 1:", 1)[0]
    assert "Normalized Coordinates: true" in sampler
    blend = tiler.split("Blend RT 0:", 1)[1].split("Viewport:", 1)[0]
    assert "Blend Shader: false" in blend and "Color Mask: 15" in blend
    assert blend.count("C: Src Alpha") == 2 and blend.count("Invert C: true") == 2
    assert re.search(r"^[a-z]+\.FMOV\.f32 R0\b", tiler, re.M)
    print("QuartzCore byte comparisons, vertex bindings, TLS and texture sampling verified offline")
    return 0


if __name__ == "__main__":
    sys.exit(main())
