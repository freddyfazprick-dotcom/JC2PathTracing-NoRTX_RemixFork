#!/usr/bin/env python3
"""Writes the shader headers (HLSL as a C string) from their .hlsl files. Usage: gen_effects_header.py [--check]"""
import pathlib
import sys

SHADERS = {'jc2fx_effects': 'k_fx_src', 'overlay': 'k_ov_src', 'world': 'k_world_src'}

here = pathlib.Path(__file__).resolve().parent
root = here if (here / 'jc2fx_effects.hlsl').exists() else here.parent
for name, var in SHADERS.items():
    src = (root / f'{name}.hlsl').read_text(encoding='utf-8')
    body = ''.join('    "%s\\n"\n' % l.replace('\\', '\\\\').replace('"', '\\"') for l in src.splitlines())
    out = f'/* generated from {name}.hlsl */\nstatic const char {var}[] =\n' + body.rstrip('\n') + ';\n'
    dst = root / (name + ('.h' if name == 'jc2fx_effects' else '_hlsl.h'))
    if '--check' not in sys.argv:
        dst.write_text(out, encoding='utf-8')
    elif dst.read_text(encoding='utf-8') != out:
        sys.exit(f'{dst.name} is out of date: run tools/gen_effects_header.py')
