#!/usr/bin/env python3
"""Makes port/include/psxsys/pc_vk_shaders.h: the Vulkan renderer's shaders.

    vkshaders.py          writes it (needs glslc)
    vkshaders.py --check  1 if it is older than the shaders it is made from

The drawing shaders are the ones of port/src/gpu_gl.c (one source for both
renderers): only their inputs are declared again, as Vulkan wants them. The
result is in git, so that building the game does not need glslc."""
import hashlib, os, re, subprocess, sys, tempfile

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
SRC = os.path.join(ROOT, "src", "gpu_gl.c")
OUT = os.path.join(ROOT, "include", "psxsys", "pc_vk_shaders.h")

DRAW = """layout(push_constant) uniform Push { ivec4 texWin; int pass; int exact; int smoothTex; int scaleI; };
"""
COPY = """layout(push_constant) uniform Push { ivec4 rect; ivec2 from; int scaleD; int exact; };
"""
SETS = """layout(set = 0, binding = 0) uniform usampler2D vram;
layout(set = 0, binding = 1) uniform sampler2D %s;
layout(set = 0, binding = 2) uniform sampler2D repTex;
layout(set = 0, binding = 3) uniform sampler2D refPal;
"""
OUTPUT = "layout(location = 0) out vec4 outColour;\n"
BETWEEN = """layout(location = 0) noperspective %(d)s vec3 uvq;
layout(location = 1) noperspective %(d)s vec3 col;
layout(location = 2) flat %(d)s uvec4 fPage;
layout(location = 3) flat %(d)s uvec4 fInfo;
layout(location = 4) flat %(d)s uvec4 fRep;
"""
# A rectangle of the target moved by `from` (its own pixels).
MOVE = """void main() { outColour = texelFetch(source, ivec2(gl_FragCoord.xy) + from, 0); }
"""
# The picture: scaleD x scaleD target pixels averaged into one, opaque.
PICTURE = """void main() {
    ivec2 p = ivec2(gl_FragCoord.xy) * scaleD + from;
    vec3 sum = vec3(0.0);
    for (int y = 0; y < scaleD; ++y)
        for (int x = 0; x < scaleD; ++x) sum += texelFetch(source, p + ivec2(x, y), 0).rgb;
    outColour = vec4(sum / float(scaleD * scaleD), 1.0);
}
"""


def gl_body(text, name):
    """A shader's code without its #version, uniform, in and out lines."""
    m = re.search(r"static const char\* const %s =\n(.*?);\n(?=\n|static)" % name, text, re.S)
    body = re.sub(r"/\*.*?\*/", "", m.group(1), flags=re.S)
    code = "".join(re.findall(r'"((?:[^"\\]|\\.)*)"', body)).encode().decode("unicode_escape")
    keep = [l for l in code.split("\n")
            if not re.match(r"(#version|uniform |out |in |layout\(|noperspective |flat )", l)]
    return "\n".join(keep).replace("gl_VertexID", "gl_VertexIndex")


def shaders():
    text = open(SRC).read()
    vertex_in = "\n".join(re.findall(r"layout\(location = \d\) in \w+ \w+;", text)) + "\n"
    return [
        ("draw_vert", "vert", vertex_in + BETWEEN % {"d": "out"} + gl_body(text, "drawVs")),
        ("draw_frag", "frag", BETWEEN % {"d": "in"} + OUTPUT + DRAW + SETS % "hires" + gl_body(text, "drawFs")),
        ("copy_vert", "vert", COPY + gl_body(text, "copyVs")),
        ("copy_frag", "frag", OUTPUT + COPY + SETS % "source" + gl_body(text, "copyFs")),
        ("full_vert", "vert", gl_body(text, "fullVs")),
        ("mask_frag", "frag", OUTPUT + SETS % "source" + gl_body(text, "maskFs")),
        ("move_frag", "frag", OUTPUT + COPY + SETS % "source" + MOVE),
        ("picture_frag", "frag", OUTPUT + COPY + SETS % "source" + PICTURE),
    ]


def main():
    made = shaders()
    digest = hashlib.sha256(repr(made).encode()).hexdigest()[:16]
    if "--check" in sys.argv:
        old = open(OUT).read() if os.path.exists(OUT) else ""
        if digest not in old:
            print("pc_vk_shaders.h is older than the shaders: run port/tools/vkshaders.py")
            return 1
        return 0
    out = ["/* Made by port/tools/vkshaders.py from port/src/gpu_gl.c (%s): do not edit. */" % digest,
           "#pragma once", "", "#include <stdint.h>", ""]
    with tempfile.TemporaryDirectory() as d:
        for name, stage, code in made:
            src, spv = os.path.join(d, name + "." + stage), os.path.join(d, name + ".spv")
            open(src, "w").write("#version 450\n" + code)
            subprocess.run(["glslc", "--target-env=vulkan1.0", "-O", src, "-o", spv], check=True)
            subprocess.run(["spirv-val", "--target-env", "vulkan1.0", spv], check=True)
            data = open(spv, "rb").read()
            words = ["0x%08x" % int.from_bytes(data[i:i + 4], "little") for i in range(0, len(data), 4)]
            out.append("static const uint32_t vk_%s[] = {" % name)
            out += ["    " + ", ".join(words[i:i + 10]) + "," for i in range(0, len(words), 10)]
            out.append("};")
    open(OUT, "w").write("\n".join(out) + "\n")
    print("%s: %d shaders, %d KB" % (os.path.relpath(OUT), len(made), os.path.getsize(OUT) // 1024))
    return 0


sys.exit(main())
