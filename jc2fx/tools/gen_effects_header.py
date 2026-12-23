#!/usr/bin/env python3
"""Write jc2fx_effects.h (the HLSL as a C string) from jc2fx_effects.hlsl. Usage: gen_effects_header.py [--check]"""
import pathlib, sys

here = pathlib.Path(__file__).resolve().parent
root = here if (here / 'jc2fx_effects.hlsl').exists() else here.parent
src = (root / 'jc2fx_effects.hlsl').read_text(encoding='utf-8')
body = ''.join('    "%s\\n"\n' % l.replace('\\', '\\\\').replace('"', '\\"') for l in src.splitlines())
out = '/* generated from jc2fx_effects.hlsl */\nstatic const char k_fx_src[] =\n' + body.rstrip('\n') + ';\n'
dst = root / 'jc2fx_effects.h'
if '--check' in sys.argv:
    if dst.read_text(encoding='utf-8') != out:
        sys.exit('jc2fx_effects.h is out of date: run tools/gen_effects_header.py')
else:
    dst.write_text(out, encoding='utf-8')
