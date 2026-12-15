#!/usr/bin/env python3
"""Prepare librw and ViceCityX GL shaders for Vulkan's explicit interfaces."""

import argparse
import re
import subprocess
from pathlib import Path


UNIFORM = re.compile(r"^[ \t]*uniform[ \t]+(\w+)[ \t]+(\w+)(\[(\w+)\])?[ \t]*;[ \t]*(?://[^\n]*)?$", re.MULTILINE)
VARYING = re.compile(r"^(\s*)(VSOUT|FSIN)\s+(\w+)\s+(\w+)\s*;", re.MULTILINE)
MAIN = re.compile(r"\bvoid\s+main\s*\(\s*(?:void)?\s*\)")
VARIANTS = {
    "im2d": ("im2d.vert", "simple.frag", ()),
    "im3d": ("im3d.vert", "simple.frag", ()),
    "im3d-no-alpha-test": ("im3d.vert", "simple.frag", ("NO_ALPHATEST",)),
    "default": ("default.vert", "simple.frag", ("DIRECTIONALS",)),
    "default-no-alpha-test": ("default.vert", "simple.frag", ("DIRECTIONALS", "NO_ALPHATEST")),
    "default-local-lights": ("default.vert", "simple.frag", ("DIRECTIONALS", "POINTLIGHTS", "SPOTLIGHTS")),
    "default-local-lights-no-alpha-test": (
        "default.vert", "simple.frag", ("DIRECTIONALS", "POINTLIGHTS", "SPOTLIGHTS", "NO_ALPHATEST")),
    "skin": ("skin.vert", "simple.frag", ("DIRECTIONALS",)),
    "skin-no-alpha-test": ("skin.vert", "simple.frag", ("DIRECTIONALS", "NO_ALPHATEST")),
    "skin-local-lights": ("skin.vert", "simple.frag", ("DIRECTIONALS", "POINTLIGHTS", "SPOTLIGHTS")),
    "skin-local-lights-no-alpha-test": (
        "skin.vert", "simple.frag", ("DIRECTIONALS", "POINTLIGHTS", "SPOTLIGHTS", "NO_ALPHATEST")),
    "material-envmap": ("matfx_env.vert", "matfx_env.frag", ()),
    "material-envmap-no-alpha-test": ("matfx_env.vert", "matfx_env.frag", ("NO_ALPHATEST",)),
    "material-envmap-local-lights": (
        "matfx_env.vert", "matfx_env.frag", ("DIRECTIONALS", "POINTLIGHTS", "SPOTLIGHTS")),
    "material-envmap-local-lights-no-alpha-test": (
        "matfx_env.vert", "matfx_env.frag", ("DIRECTIONALS", "POINTLIGHTS", "SPOTLIGHTS", "NO_ALPHATEST")),
}
GAME_VARIANTS = {
    "vc-drops": ("im2d_UV2.vert", "screenDroplet.frag", ()),
    "vc-color-filter": ("im2d.vert", "colourfilterVC.frag", ()),
    "vc-contrast": ("im2d.vert", "contrast.frag", ()),
    "vc-world": ("default_UV2.vert", "neoWorldVC.frag", ()),
    "vc-vehicle": ("neoVehicle.vert", "neoVehicle.frag", ("DIRECTIONALS",)),
    "vc-gloss": ("neoGloss.vert", "neoGloss.frag", ()),
    "vc-rim": ("neoRim.vert", "simple.frag", ("DIRECTIONALS",)),
    "vc-rim-skin": ("neoRimSkin.vert", "simple.frag", ("DIRECTIONALS",)),
}
for material in ("vc-world", "vc-vehicle", "vc-gloss", "vc-rim", "vc-rim-skin"):
    vertex, fragment, defines = GAME_VARIANTS[material]
    GAME_VARIANTS[material + "-no-alpha-test"] = (vertex, fragment, (*defines, "NO_ALPHATEST"))


def prepare(vertex, fragment, defines, point_size=False, immediate_alpha=False):
    array_sizes = dict(re.findall(r"^\s*#define\s+(\w+)\s+(\d+)\s*$", vertex + fragment, re.MULTILINE))
    uniforms = {}
    samplers = {}

    for match in UNIFORM.finditer(vertex + "\n" + fragment):
        datatype, name, _, length = match.groups()
        if datatype.startswith("sampler"):
            if length:
                raise ValueError(f"array sampler unsupported: {name}")
            if name in samplers and samplers[name] != datatype:
                raise ValueError(f"sampler type differs between stages: {name}")
            samplers[name] = datatype
            continue
        array = ""
        if length:
            array = f"[{int(array_sizes.get(length, length))}]"
        field = f"{datatype} {name}{array};"
        if name in uniforms and uniforms[name] != field:
            raise ValueError(f"uniform declaration differs between stages: {name}")
        uniforms[name] = field

    varyings = {}
    for match in VARYING.finditer(vertex + "\n" + fragment):
        _, _, datatype, name = match.groups()
        if name in varyings and varyings[name][1] != datatype:
            raise ValueError(f"varying type differs between stages: {name}")
        if name not in varyings:
            varyings[name] = (len(varyings), datatype)

    prologue = "#version 450\n" + "".join(f"#define {name}\n" for name in defines)
    prologue += "#define VSIN(index) layout(location = index) in\n"
    prologue += "#define FRAGCOLOR(value) (fragColor = value)\n"
    if uniforms:
        fields = "\n".join(f"    {field}" for field in uniforms.values())
        prologue += f"layout(std140, set = 0, binding = 0) uniform DrawUniforms {{\n{fields}\n}};\n"
    for binding, (name, datatype) in enumerate(sorted(samplers.items()), start=1):
        prologue += f"layout(set = 0, binding = {binding}) uniform {datatype} {name};\n"

    def replace_varying(match):
        prefix, qualifier, datatype, name = match.groups()
        return f"{prefix}layout(location = {varyings[name][0]}) {'out' if qualifier == 'VSOUT' else 'in'} {datatype} {name};"

    vertex = VARYING.sub(replace_varying, UNIFORM.sub("", vertex))
    if "u_xform" in uniforms:
        vertex = ("layout(push_constant) uniform ImmediateTarget { layout(offset = 16) vec4 immediateTransform; };\n"
                  + re.sub(r"\bu_xform\b", "immediateTransform", vertex))
    vertex, mains = MAIN.subn("void rw_main()", vertex)
    if mains != 1:
        raise ValueError("expected a single vertex entry point")
    vertex += "\nvoid main() {\n    rw_main();\n    gl_Position.y = -gl_Position.y;\n    gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5;\n"
    if point_size:
        vertex += "    gl_PointSize = 1.0;\n"
    vertex += "}\n"
    fragment = VARYING.sub(replace_varying, UNIFORM.sub("", fragment))
    fragment = re.sub(r"\bout\s+vec4\s+fragColor\s*;", "layout(location = 0) out vec4 fragColor;", fragment)
    if immediate_alpha:
        fragment = ("layout(push_constant) uniform ImmediateAlpha { vec2 immediateAlphaRef; };\n"
                    + re.sub(r"\bu_alphaRef\b", "immediateAlphaRef", fragment))
    return prologue + vertex, prologue + fragment


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("shader_dir", type=Path)
    parser.add_argument("output_dir", type=Path)
    parser.add_argument("--compiler", default="glslangValidator")
    parser.add_argument("--game-shader-dir", type=Path)
    parser.add_argument("--variant", action="append", choices=[*VARIANTS, *GAME_VARIANTS])
    args = parser.parse_args()
    if not args.game_shader_dir and any(name in GAME_VARIANTS for name in args.variant or []):
        parser.error("Vice City shader variants require --game-shader-dir")
    args.output_dir.mkdir(parents=True, exist_ok=True)
    variants = {**VARIANTS, **GAME_VARIANTS} if args.game_shader_dir else VARIANTS
    for name, (vs, fs, defines) in variants.items():
        if args.variant and name not in args.variant:
            continue
        source_dir = args.game_shader_dir if name in GAME_VARIANTS else args.shader_dir
        vertex = (args.shader_dir / "header.vert").read_text() + "\n" + (source_dir / vs).read_text()
        fragment = (args.shader_dir / "header.frag").read_text() + "\n" + (source_dir / fs).read_text()
        immediate_alpha = name in ("im2d", "vc-color-filter", "vc-contrast")
        stages = prepare(vertex, fragment, defines, point_size=name == "im2d" or name.startswith("im3d"),
                         immediate_alpha=immediate_alpha)
        for stage, source in zip(("vert", "frag"), stages):
            translated = args.output_dir / f"{name}.{stage}"
            translated.write_text(source, encoding="utf-8")
            subprocess.run([args.compiler, "-V", str(translated), "-o", str(translated.with_suffix(f".{stage}.spv"))],
                           check=True)


if __name__ == "__main__":
    main()
