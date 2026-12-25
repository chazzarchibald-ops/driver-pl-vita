"""DPL's shaders for the vitaGL renderer, from Xita's offline translators (shader_recomp_gen.py for the vertex
programs, pixelshader_recomp_gen.py for the register-combiner definitions), embedded as Cg source into
dpl/dpl_shaders_gen.c. The console compiles them through vitaGL (SceShaccCg) the first time each is used and
keeps the result in ux0:data/shader_cache.

    py -3 tools/gen_dpl_shaders.py          (after shaders_dpl/ is regenerated, see README)

What is changed in Xita's output, and why:
  vertex  - the AppIn struct becomes plain parameters xin<N> (N = the Xbox v-register), so the renderer binds
            attribute N by the name "xin<N>" (glBindAttribLocation); not a<N>: the translation names the NV2A
            address register a0, and a program using it then failed to compile (and the console crashed);
          - a //@BGRA@ marker after the attribute loads: the renderer puts `vN = vN.zyxw;` there for inputs
            whose vertex format is D3DCOLOR (stored B, G, R, A; the GPU reads R first);
          - every program writes the whole output set the fragment programs read (COLOR0, COLOR1,
            TEXCOORD0..3, the fog factor in TEXCOORD7), the ones it doesn't compute as the NV2A's defaults,
            so any vertex program links with any fragment program.
  fragment - unchanged.

The table is keyed by the FNV-1a of the vertex program blob (what xd3d_dpl.inc's shader objects carry) and by
the guest address of the pixel shader definition (what SetPixelShader leaves in xd3d_state.ps_def), with the
FNV-1a of the definition's 240 bytes as a second key for a copy of it elsewhere.

Generated output is derived from the game: keep it out of any distribution, like recomp/code_*.c.
"""
import json
import os
import re
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
SH = os.path.join(ROOT, 'shaders_dpl')
OUT = os.path.join(ROOT, 'dpl', 'dpl_shaders_gen.c')

FULL_OUTPUTS = [  # name, type, semantic, NV2A default when the program doesn't write it
    ('color0', 'float4', 'COLOR0', 'float4(0.0, 0.0, 0.0, 1.0)'),
    ('color1', 'float4', 'COLOR1', 'float4(0.0, 0.0, 0.0, 1.0)'),
    ('texcoord0', 'float4', 'TEXCOORD0', 'float4(0.0, 0.0, 0.0, 1.0)'),
    ('texcoord1', 'float4', 'TEXCOORD1', 'float4(0.0, 0.0, 0.0, 1.0)'),
    ('texcoord2', 'float4', 'TEXCOORD2', 'float4(0.0, 0.0, 0.0, 1.0)'),
    ('texcoord3', 'float4', 'TEXCOORD3', 'float4(0.0, 0.0, 0.0, 1.0)'),
    ('fog', 'float', 'TEXCOORD7', '1.0'),   # no fog: the default final combiner is lerp(fog, r0, fog.a)
]


def fnv(b):
    h = 0x811C9DC5
    for x in b:
        h = ((h ^ x) * 0x01000193) & 0xFFFFFFFF
    return h


def c_string(src):
    out = []
    for line in src.split('\n'):
        out.append('"' + line.replace('\\', '\\\\').replace('"', '\\"') + '\\n"')
    return '\n'.join(out)


def convert_vs(src, name):
    m = re.search(r'struct AppIn\s*\{(.*?)\};\s*', src, re.S)
    if not m:
        raise ValueError(name + ': no AppIn')
    members = re.findall(r'(float\d?)\s+(\w+)\s*:\s*(\w+);\s*//\s*v(\d+)', m.group(1))
    src = src[:m.start()] + src[m.end():]
    params, inputs = [], 0
    for typ, member, sem, reg in members:
        params.append('%s xin%s : %s' % (typ, reg, sem))
        src = re.sub(r'\bIN\.%s\b' % member, 'xin' + reg, src)
        inputs |= 1 << int(reg)
    mm = re.search(r'VertOut main\(AppIn IN,\s*(uniform float4 c\[\d+\])\)', src)
    if not mm:
        raise ValueError(name + ': no main(AppIn IN, uniform c[])')
    src = src[:mm.start()] + 'VertOut main(%s)' % ', '.join(params + [mm.group(1)]) + src[mm.end():]
    if '    // --- register file' not in src:
        raise ValueError(name + ': no register file marker')
    src = src.replace('    // --- register file', '    //@BGRA@\n\n    // --- register file', 1)
    # the full output set
    vo = re.search(r'struct VertOut\s*\{(.*?)\};', src, re.S)
    have = set(re.findall(r'\s(\w+)\s*:\s*\w+;', vo.group(1)))
    add = [o for o in FULL_OUTPUTS if o[0] not in have]
    body = vo.group(1).rstrip() + ''.join('\n    %s %-11s : %s;   // not written: NV2A default' % (t, n, s)
                                          for n, t, s, _ in add) + '\n'
    src = src[:vo.start(1)] + body + src[vo.end(1):]
    src = src.replace('    return OUT;', ''.join('    OUT.%s = %s;\n' % (n, d) for n, _, _, d in add) + '    return OUT;', 1)
    cm = re.search(r'C_BASE = (-?\d+)', src)
    cn = re.search(r'uniform float4 c\[(\d+)\]', src)
    return src, int(cm.group(1)) if cm else 0, int(cn.group(1)), inputs


def main():
    img = open(os.path.join(ROOT, 'dpl_image.bin'), 'rb').read()
    base = struct.unpack_from('<I', img, 0)[0]
    data = img[8:]
    index = json.load(open(os.path.join(SH, 'vs_index.json')))      # fnv -> VA
    by_va = {int(v, 16): int(k, 16) for k, v in index.items()}
    vs_rows, ps_rows, blobs = [], [], []
    for fn in sorted(os.listdir(SH)):
        m = re.fullmatch(r'vs_([0-9A-F]{8})\.cg', fn)
        if not m:
            continue
        va = int(m.group(1), 16)
        src, c_base, c_count, inputs = convert_vs(open(os.path.join(SH, fn), encoding='utf-8').read(), fn)
        sym = 'vs_%08X' % va
        blobs.append('static const char %s[] =\n%s;\n' % (sym, c_string(src)))
        vs_rows.append('    { 0x%08Xu, 0x%08Xu, %d, %d, 0x%04Xu, %s },' % (by_va[va], va, c_base, c_count, inputs, sym))
    psdir = os.path.join(SH, 'ps')
    for fn in sorted(os.listdir(psdir)):
        if not fn.endswith('.frag.cg'):
            continue
        src = open(os.path.join(psdir, fn), encoding='utf-8').read()
        va = int(re.search(r'source def: VA 0x([0-9A-Fa-f]+)', src).group(1), 16)
        tex = 0
        for t in re.findall(r'uniform sampler(?:2D|CUBE|3D) tex(\d)', src):
            tex |= 1 << int(t)
        h = fnv(data[va - base:va - base + 0xF0])
        sym = 'ps_%08X' % va
        blobs.append('static const char %s[] =\n%s;\n' % (sym, c_string(src)))
        ps_rows.append('    { 0x%08Xu, 0x%08Xu, 0x%Xu, %s },' % (va, h, tex, sym))
    with open(OUT, 'w', encoding='utf-8', newline='\n') as f:
        f.write('/* dpl_shaders_gen.c - generated by tools/gen_dpl_shaders.py from Xita\'s shader translators run on\n'
                ' * the retail XBE (shaders_dpl/). Do not edit; derived from the game: never distribute. */\n')
        f.write('#include "dpl_shaders.h"\n\n')
        f.write('\n'.join(blobs))
        f.write('\nconst dpl_vs_source dpl_vs_sources[] = {\n%s\n};\nconst unsigned dpl_vs_source_count = %d;\n'
                % ('\n'.join(vs_rows), len(vs_rows)))
        f.write('\nconst dpl_ps_source dpl_ps_sources[] = {\n%s\n};\nconst unsigned dpl_ps_source_count = %d;\n'
                % ('\n'.join(ps_rows), len(ps_rows)))
    print('%d vertex, %d fragment shaders -> %s' % (len(vs_rows), len(ps_rows), OUT))


if __name__ == '__main__':
    sys.exit(main())
