#!/usr/bin/env python3
"""Set up's lighting shader step (run for every player; it was an experimental Set up box until its A/B).

The game's deferred lighting pass is one large fragment shader. On PC it is the most expensive single draw of a frame
(about 17% of the GPU frame at 4K in the 0.3.1 traces). This tool takes the player's own translated copy of that shader
from the shader cache, decompiles it to GLSL with spirv-cross, makes two edits to the text, compiles it again with
glslang and writes the result to a folder beside the cache. The runtime uses a module from that folder in place of the
translated one ([nvn] edited_shaders). The translated shader is never changed, and nothing here contains game code:
the edits are rules applied to whatever the player's shader decompiles to.

The edits:
  probes       The loop over reflection probes reads two cube maps for every probe near the pixel, also when the probe's
               weight at the pixel is 0. Such a probe adds exactly nothing (weight * log2(colour)), so its box projection
               and cube-map reads go behind `if (weight > 0.0)`. The result is the same.
  fake_loops   The translator turns the shader's jump tables (BRX) into a chain of compares and gotos, and the structuring step
               then wraps an if/else in a do-while that runs at most twice, steered by flags, so the else can be reached again.
               The driver cannot see that the flag paths exclude each other, so values set under one flag stay live across the
               loop's back edge, which costs registers (the shader is limited by registers per thread). Four such loops (a sun-
               shadow cascade switch and its inner loop, a second cascade switch, the light-type switch inside the light loop) become plain blocks: each body still
               runs once, in the same order. Exact. Off by default (--edits) until measured.
  sun_shadows  The sun shadow filter reads 25 samples per pixel. Five spread-out samples are read first; the full 25 are
               read only where those five disagree (the soft edge of a shadow). Not exact: a shadow thinner than the
               filter that all five miss would change.

A shader this was not written for is left alone: the edit is applied only to a module whose SHA-256 is in TESTED (unless
--allow-untested), and only when every anchor it expects is found. A translator update changes the module's SHA-256; then, when the
shader verifier (nxrt_shader_verify, runtime/apps/shader_verify.cpp) is at hand, the exact edits alone are made first and run against the
translated shader on the GPU with the same seeded finite inputs (--finite): only if every output word matches is that checked module
written, with the exact edits alone (sun_shadows, not exact, and fake_loops, which the verifier's loop budget can't compare, wait for a
review of the new translation: a new TESTED hash for sun_shadows, new loop ids for fake_loops). Otherwise the shader is left alone and edit.json says why, so a translator update can no longer drop the edit without a word. Measured on an RTX 3090 Ti at 4K DLAA: the pass went
from 1.85 ms to 1.30 ms and a walk through the town from 88.3 to 90.9 fps, with matching screenshots.

usage: lighting_edit.py --spirv <shader cache>/spirv --out <shader cache>/edited [--spirv-cross exe] [--glslang exe] [--verify exe] [--edits a,b,..]
       lighting_edit.py --self-test
Exit code 0: done (a shader left alone is not an error; the lines say what happened). 1: bad arguments or missing tools.
"""
import argparse
import hashlib
import json
import math
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile

TOOL_VERSION = 4

# hash of the game's shader (the cache's file name) -> the edits to make, in order (Set up's default; --edits picks others)
TARGETS = {
    "6385c299b541c5be": ("sun_shadows", "probes"),
}

# SHA-256 of the translated modules (shader_cache/spirv/<hash>.spv) the edits were measured on or reviewed for
TESTED = {
    "6385c299b541c5be": {
        "46d146908da5b40a570c9651fee963b532a94733724a86ce572919d5d6257ebd",   # translator 5
        # translator 6 (rounding modes): the three shadow filters are the same code line for line, and both edits on it give the same
        # output as both edits on translator 5's (verifier, 2 seeds, finite); probes alone against the plain module: 8 seeds
        "6b918beff3213e126b6a1036f5428c4109e96483fc5770e660e716b157994e04",
    },
}

SUN_PROBES = 5


class Skip(Exception):
    """The shader is not the shape this edit was written for; it is left alone."""


class ToolFail(Exception):
    """A tool the edit needs (spirv-cross, glslang, the verifier) is missing, failed or did not run. Unlike Skip this is not a property of
    the shader, so the run ends with EXIT_RETRY and the shaders listed under "failed" in edit.json: setup.py then writes no marker, the
    launcher a retry marker, and the next Set up run tries again (the game uses the translated shader meanwhile)."""


class ToolReject(ToolFail):
    """spirv-cross or glslang ran and refused this shader. On a shader the edit was measured on that means a broken tool (retried); on
    one it was not measured on, the edit most likely does not fit it and the shader is left alone. A tool that did not run or timed out
    is a plain ToolFail and always retried."""


EXIT_RETRY = 3


def _need(cond, what):
    if not cond:
        raise Skip(what)


# ---------------------------------------------------------------------------------------------------------------------
# edit: sun shadow filter

_TAP_A = re.compile(r'^(\s*)bool (_\d+) = texture\((fp_t_\w+), (vec2\(.*\))\)\.x >= (_\d+);$')
_TAP_B = re.compile(r'^(\s*)if \(!\(texture\((fp_t_\w+), (vec2\(.*\))\)\.x >= (_\d+)\)\)$')
_TAP_ANY = re.compile(r'texture\(fp_t_\w+, vec2\(.*\)\)\.x >= _\d+')
_DECL = re.compile(r'^(\s*)(precise float|float|int|bool|uint|vec2|vec3|vec4) (_\d+) = (.*);$')
_PRECISE = re.compile(r'^\s*precise float (_\d+) = (.*);$')
_TAP_UV = re.compile(r'vec2\(fma\(fma\((_\d+), (-?[\d.e+-]+), (-?_\d+)\), (_\d+), (_\d+)\), '
                     r'fma\(fma\((_\d+), (-?[\d.e+-]+), (-?_\d+)\), (_\d+), (_\d+)\)\)$')


def _hoist(body, ind):
    """Declarations inside `body` become plain assignments; returns (declarations to put before it, the new body)."""
    decls, real = [], []
    for l in body:
        m = _DECL.match(l)
        if m:
            decls.append(f"{ind}{m[2]} {m[3]};")
            real.append(f"{m[1]}{m[3]} = {m[4]};")
        else:
            real.append(l)
    return decls, real


def edit_sun_shadows(src, probes=SUN_PROBES):
    """Each run of 20 or more shadow-map compares against one reference becomes
    `if (the probe samples disagree) { the run as it was } else { the run with every compare a constant }`."""
    defs = {m[1]: m[2] for m in (_PRECISE.match(l) for l in src) if m}
    taps = []
    for i, l in enumerate(src):
        m = _TAP_A.match(l)
        if m:
            taps.append(dict(i=i, end=i, ind=m[1], tex=m[3], uv=m[4], ref=m[5]))
            continue
        m = _TAP_B.match(l)
        if m:
            _need(i + 3 < len(src) and src[i + 1].strip() == '{' and src[i + 3].strip() == '}', "a shadow compare with an unexpected body")
            taps.append(dict(i=i, end=i + 3, ind=m[1], tex=m[2], uv=m[3], ref=m[4]))
    groups = {}
    for t in taps:
        groups.setdefault((t['tex'], t['ref']), []).append(t)
    blocks = [(k, g) for k, g in groups.items() if len(g) >= 20]
    _need(blocks, "no 20-sample shadow filter found")
    rep, n = {}, 0
    for (tex, ref), g in blocks:
        n += 1
        pts = []
        for t in g:
            m = _TAP_UV.match(t['uv'])
            _need(m, "a shadow sample position of an unexpected form")
            a, b = m[3].lstrip('-'), m[8].lstrip('-')
            _need(a in defs and b in defs, "a shadow sample offset is not a simple product")
            oy = re.search(r'\(?(-?[\d.e+-]+)\)?$', defs[a])
            _need(oy, "a shadow sample offset has no constant")
            inl = t['uv'].replace(a, '(' + defs[a] + ')')
            if b != a:
                inl = inl.replace(b, '(' + defs[b] + ')')
            t['inl'] = inl
            pts.append((float(m[2]), float(oy[1])))
        # the probes: the sample nearest the centre, then each time the sample farthest from those chosen
        chosen = [min(range(len(g)), key=lambda j: math.hypot(*pts[j]))]
        while len(chosen) < probes:
            chosen.append(max((j for j in range(len(g)) if j not in chosen),
                              key=lambda j: min(math.hypot(pts[j][0] - pts[c][0], pts[j][1] - pts[c][1]) for c in chosen)))
        first, last, ind = g[0]['i'], g[-1]['end'], g[0]['ind']
        body = src[first:last + 1]
        _need(sum(l.count('{') - l.count('}') for l in body) == 0, "a shadow filter that is not one block")
        decls, real = _hoist(body, ind)
        const = [_TAP_ANY.sub(f'sh{n}_lit', l) for l in real]
        _need(not any('texture(' in l for l in const), "a texture read in the shadow filter that is not a compare")
        pre = decls + [f"{ind}bool sh{n}_p{k} = texture({tex}, {g[j]['inl']}).x >= {ref};" for k, j in enumerate(chosen)]
        pre.append(f"{ind}bool sh{n}_lit = " + ' && '.join(f'sh{n}_p{k}' for k in range(probes)) + ';')
        pre.append(f"{ind}bool sh{n}_mixed = !sh{n}_lit && (" + ' || '.join(f'sh{n}_p{k}' for k in range(probes)) + ');')
        rep[first] = pre + [f"{ind}if (sh{n}_mixed)", f"{ind}{{"] + real + [f"{ind}}}", f"{ind}else", f"{ind}{{"] + const + [f"{ind}}}"]
        for i in range(first + 1, last + 1):
            rep[i] = []
    out = []
    for i, l in enumerate(src):
        out += rep[i] if i in rep else [l]
    return out, f"{n} shadow filter(s) of {len(blocks[0][1])} samples behind {probes} probes"


# ---------------------------------------------------------------------------------------------------------------------
# edit: reflection probe loop

# Names in the decompiled text are the module's own result ids, which any translator change can move, so the loop is found by its
# shape: six accumulators  new = fma(weight, log2(colour), old)  with one weight, after two cube map reads.
_PROBE_ACC = re.compile(r'(?:float )?(_\d+) = fma\((_\d+), log2\(.*\), (_\d+)\);')

# lines the edit may skip: `type _1 = ...;` or `_1 = ...;`, and a declaration alone
_PROBE_SET = re.compile(r'(?:(?:precise )?\w+ )?(_\d+) = [^;]*;')
_PROBE_VAR = re.compile(r'(?:precise )?\w+ _\d+;')
# what they may call: built-ins that only compute their result from their arguments (no out argument, no derivatives or subgroup reads)
_PROBE_CALLS = {'if', 'fma', 'log2', 'exp2', 'log', 'exp', 'pow', 'sqrt', 'inversesqrt', 'sin', 'cos', 'abs', 'sign', 'min', 'max', 'clamp', 'mix', 'step',
                'floor', 'ceil', 'trunc', 'round', 'roundEven', 'fract', 'dot', 'cross', 'length', 'normalize', 'isnan', 'isinf', 'not', 'any', 'all',
                'float', 'int', 'uint', 'bool', 'vec2', 'vec3', 'vec4', 'ivec2', 'ivec3', 'ivec4', 'uvec2', 'uvec3', 'uvec4', 'bvec2', 'bvec3', 'bvec4',
                'floatBitsToInt', 'floatBitsToUint', 'intBitsToFloat', 'uintBitsToFloat', 'bitfieldExtract', 'bitfieldInsert', 'bitCount', 'findLSB', 'findMSB',
                'packHalf2x16', 'unpackHalf2x16', 'textureLod', 'texelFetch', 'textureSize', 'nonuniformEXT', 'sampler2D', 'sampler2DArray', 'sampler3D',
                'samplerCube', 'samplerCubeArray'}


def edit_probes(src):
    """In the probe loop, the lines between the weight and the accumulators run only when the weight is above 0."""
    by_weight = {}
    for i, l in enumerate(src):
        m = _PROBE_ACC.fullmatch(l.strip())
        if m:
            by_weight.setdefault(m.group(2), []).append((i, m.group(1), m.group(3)))
    indent = lambda l: len(l) - len(l.lstrip())

    def loop_start(weight, acc):
        """The line of the copy right before the box test, when what follows it, up to the last accumulator, is one block with two cube
        reads and the weight is set before it. Copies further up fit too, but there the weight's own sum would be skipped: the last one."""
        b = acc[-1][0]
        for i in range(acc[0][0] - 1, max(0, b - 140) - 1, -1):
            body = src[i + 1:b + 1]
            if (re.fullmatch(r'float _\d+ = _\d+;', src[i].strip()) and body[0].strip().startswith('if (')
                    and indent(src[i]) == indent(body[0]) == indent(src[b])
                    and sum(l.count('{') - l.count('}') for l in body) == 0
                    and sum('textureLod(' in l and 'samplerCube' in l for l in body) == 2
                    and any(l.strip().startswith(f'float {weight} = ') for l in src[:i])):
                return i
        return None
    # the shader has other groups of six such sums; only the probe loop's has that start
    loops = [(w, acc, i) for w, acc in by_weight.items() if len(acc) == 6 and (i := loop_start(w, acc)) is not None]
    _need(len(loops) == 1, f"{len(loops)} loops of the probe loop's shape instead of one")
    weight, acc, start = loops[0]
    news, olds = [n for _, n, _ in acc], [o for _, _, o in acc]
    _need(len(set(news)) == 6 and len(set(olds)) == 6 and not set(news) & set(olds), "the probe accumulators are not six separate values")
    a, b = start + 1, acc[-1][0]
    body = src[a:b + 1]
    depth = 0
    for l in body:
        depth += l.count('{') - l.count('}')
        _need(depth >= 0, "the probe loop's sums are in another block than its box test")
    # only tests and assignments to whole values: no output, buffer or image writes, loops, break or discard
    set_here = set()
    for l in body:
        t = l.strip()
        m = _PROBE_SET.fullmatch(t)
        _need((m or t in ('', '{', '}', 'else') or re.fullmatch(r'(?:else )?if \(.*\)', t) or _PROBE_VAR.fullmatch(t))
              and set(re.findall(r'(\w+)\s*\(', t)) <= _PROBE_CALLS and len(re.findall(r'(?<![=<>!])=(?!=)', t)) <= 1 and not re.search(r'\+\+|--|[-+*/%&|^]=', t), f"a line of the probe loop is not a plain assignment or test: {t[:60]}")
        if m:
            set_here.add(m.group(1))
    for n in news:
        sets = [l for l in body if (m := _PROBE_SET.fullmatch(l.strip())) and m.group(1) == n]
        _need(len(sets) == 1 and indent(sets[0]) == indent(src[a]), f"the probe accumulator {n} is not set exactly once, on every path")
    # apart from the accumulators, skipped lines set nothing that is read outside them: not later, not in the next round of the loop
    set_here -= set(news)
    names = lambda l: set(re.findall(r'\b_\d+\b', l))
    outside = {weight} | set(olds)
    for l in src[b + 1:]:
        if not _PROBE_VAR.fullmatch(l.strip()):
            outside |= names(l)
    # before the block, setting such a value is fine when it is done anew each round: in the block's own scope (the box test's
    # values). Set only further out, the block could read what its last round left.
    scope = next((i for i in range(start, -1, -1) if src[i].strip() and indent(src[i]) < indent(src[a])), 0)
    set_out, set_anew = set(), set()
    for i, l in enumerate(src[:a]):
        m = _PROBE_SET.fullmatch(l.strip())
        if m:
            (set_anew if i > scope and indent(l) == indent(src[a]) else set_out).add(m.group(1))
            outside |= names(l.split(' = ', 1)[1])
        elif not _PROBE_VAR.fullmatch(l.strip()):
            outside |= names(l)
    # declared further out without a start value: the block has to set it on every path before reading it
    for l in src[:scope]:
        if _PROBE_VAR.fullmatch(l.strip()):
            set_out.add(l.strip()[:-1].split()[-1])
    for v in (set_here & set_out) - set_anew:
        first = next(l for l in body if v in names(l))
        m = _PROBE_SET.fullmatch(first.strip())
        if m and m.group(1) == v and indent(first) == indent(src[a]) and v not in names(first.split(' = ', 1)[1]):
            set_anew.add(v)
    bad = set_here & (outside | (set_out - set_anew))
    _need(not bad, f"values set in the probe loop are used outside it: {', '.join(sorted(bad))}")
    ind = src[a][:len(src[a]) - len(src[a].lstrip())]
    decls, real = _hoist(body, ind)
    skip = [f"{ind}    {new} = {old};" for new, old in zip(news, olds)]
    new_body = decls + [f"{ind}if ({weight} > 0.0)", f"{ind}{{"] + real + [f"{ind}}}", f"{ind}else", f"{ind}{{"] + skip + [f"{ind}}}"]
    return src[:a] + new_body + src[b + 1:], "probes with weight 0 skipped"


# ---------------------------------------------------------------------------------------------------------------------
# edit: dispatch loops from the jump tables

# The closing line of each loop, as spirv-cross writes it for _FAKE_LOOPS_SHA's module (its own result ids); the count of `break;`
# that belong to the loop itself (they jump to its end, which after the edit is where the block ends anyway).
_FAKE_LOOPS = (
    ('} while (_534);', 0),                              # sun shadow cascade switch, outer
    ('} while ((_544 || _542) || _540);', 0),            # sun shadow cascade switch, inner
    ('} while ((_896 || _894) || _892);', 0),            # second cascade switch
    ('} while ((_1484 || _1482) || _1480);', 1),         # light type switch, inside the light loop
)
_FAKE_LOOPS_SHA = "46d146908da5b40a570c9651fee963b532a94733724a86ce572919d5d6257ebd"   # the one module those ids were read from
_LOOP_HEAD = re.compile(r'^(do|for \(.*\)|while \(.*\)|switch \(.*\))$')


def _block_end(src, o):
    """Index of the line closing the block whose '{' line is src[o] (blocks are on lines of their own, as spirv-cross writes them)."""
    d = 0
    for i in range(o, len(src)):
        t = src[i].strip()
        if t == '{':
            d += 1
        elif t == '}' or t.startswith('} while'):
            d -= 1
            if d == 0:
                return i
    raise Skip("a block that does not close")


def edit_fake_loops(src):
    """Each do { if (..) {A} else {B} [if (flag) { continue; } ...] } while (flags); listed in _FAKE_LOOPS becomes { if (..) {A} {B} }.
    The checks below prove the shape, not that A always sets a flag that makes the test false and B clears it again: that was read off
    _FAKE_LOOPS_SHA's module (reviewed in PR #259), which the result-id anchors stand for. Do not use it with --allow-untested on another module."""
    drop, repl = set(), {}
    for close, nbreak in _FAKE_LOOPS:
        hits = [i for i, l in enumerate(src) if l.strip() == close]
        _need(len(hits) == 1, f"the loop ending '{close}' was not found once")
        w = hits[0]
        # the loop's '{': walk back over balanced blocks
        d, o = 0, None
        for i in range(w, -1, -1):
            t = src[i].strip()
            if t == '}' or t.startswith('} while'):
                d += 1
            elif t == '{':
                d -= 1
                if d == 0:
                    o = i
                    break
        _need(o is not None and o > 0 and src[o - 1].strip() == 'do', f"the loop ending '{close}' does not start with do")
        _need(src[o + 1].strip().startswith('if (') and src[o + 2].strip() == '{', f"the loop ending '{close}' does not start with an if")
        e1 = _block_end(src, o + 2)
        _need(src[e1 + 1].strip() == 'else' and src[e1 + 2].strip() == '{', f"the loop ending '{close}' has no else")
        e2 = _block_end(src, e1 + 2)
        tail = src[e2 + 1:w]
        _need(len(tail) % 4 == 0 and all(tail[k].strip().startswith('if (') and tail[k + 1].strip() == '{' and tail[k + 2].strip() == 'continue;'
                                         and tail[k + 3].strip() == '}' for k in range(0, len(tail), 4)),
              f"the loop ending '{close}' has more after its else than flag tests")
        # breaks and continues that belong to this loop (not to a loop or switch inside it)
        own_break, own_cont, stack, pending = [], [], [], False
        for i in range(o + 1, e2 + 1):
            t = src[i].strip()
            if _LOOP_HEAD.match(t):
                pending = True
            elif t == '{':
                stack.append(pending)
                pending = False
            elif t == '}' or t.startswith('} while'):
                stack.pop()
            elif not any(stack):
                if t == 'break;':
                    own_break.append(i)
                elif t == 'continue;':
                    own_cont.append(i)
        _need(not own_cont, f"the loop ending '{close}' continues from inside its body")
        _need(len(own_break) == nbreak, f"the loop ending '{close}' breaks {len(own_break)} time(s), {nbreak} expected")
        for i in own_break:
            # the break was the block's last statement before the loop's end: nothing runs between it and the end
            k = i + 1
            while k <= e2 and src[k].strip() == '}':
                k += 1
            _need(k == e2 + 1, f"a break in the loop ending '{close}' is not at the end of its body")
            repl[i] = src[i].replace('break;', ';')
        drop |= {o - 1, e1 + 1} | set(range(e2 + 1, w))
        repl[w] = src[w][:len(src[w]) - len(src[w].lstrip())] + '}'
    out = [repl.get(i, l) for i, l in enumerate(src) if i not in drop]
    bal = lambda ls: sum(l.strip() == '{' for l in ls) - sum(l.strip() == '}' or l.strip().startswith('} while') for l in ls)
    _need(bal(out) == bal(src), "the edit left the braces unbalanced")
    return out, f"{len(_FAKE_LOOPS)} dispatch loops made plain blocks"


EDITS = {"sun_shadows": edit_sun_shadows, "probes": edit_probes, "fake_loops": edit_fake_loops}
# the edits whose result is the same, word for word: the ones the shader verifier can check on a translation they were not measured on
EXACT_EDITS = ("probes", "fake_loops")


# ---------------------------------------------------------------------------------------------------------------------
# names

_BLOCK_OPEN = re.compile(r'^(layout\(.*\) (?:uniform|buffer) )(\w+)$')
_BLOCK_CLOSE = re.compile(r'^\} (\w+);$')


def keep_block_names(src):
    """The runtime finds out what a uniform or storage block is from its variable's name (support_buffer, fp_c5, fp_s0, ...). In the
    translated module the block type and its variable share that name, which GLSL cannot say, so spirv-cross calls the variable
    <name>_1. Here the type becomes <name>_t and the variable gets the name back, so the compiled module names it as before."""
    out = list(src)
    renames = {}
    i = 0
    while i < len(out):
        m = _BLOCK_OPEN.match(out[i])
        if m and i + 1 < len(out) and out[i + 1].strip() == '{':
            j = i + 2
            while j < len(out) and not out[j].startswith('}'):
                j += 1
            c = _BLOCK_CLOSE.match(out[j]) if j < len(out) else None
            if c and c[1] == m[2] + '_1':
                out[i] = m[1] + m[2] + '_t'
                out[j] = '} ' + m[2] + ';'
                renames[c[1]] = m[2]
            i = j
        i += 1
    if not renames:
        return out
    pat = re.compile(r'\b(' + '|'.join(re.escape(k) for k in renames) + r')\b')
    return [pat.sub(lambda x: renames[x[1]], l) for l in out]


# ---------------------------------------------------------------------------------------------------------------------
# SPIR-V checks (no tools needed)

def _words(data):
    if len(data) < 20 or len(data) % 4:
        raise Skip("not a SPIR-V module")
    w = struct.unpack(f'<{len(data) // 4}I', data)
    if w[0] != 0x07230203:
        raise Skip("not a SPIR-V module")
    return w


def _string(w, i, n):
    b = b''.join(struct.pack('<I', x) for x in w[i:i + n])
    return b.split(b'\0', 1)[0].decode('utf-8', 'replace')


def interface(data):
    """(version, {(set, binding): variable name}, {(storage class, location)}, execution modes) of a module."""
    w = _words(data)
    sets, bindings, locs, storage, modes, names = {}, {}, {}, {}, set(), {}
    i = 5
    while i < len(w):
        op, n = w[i] & 0xffff, w[i] >> 16
        if n == 0:
            raise Skip("a damaged SPIR-V module")
        if op == 5 and n >= 3:       # OpName
            names[w[i + 1]] = _string(w, i + 2, n - 2)
        elif op == 71 and n >= 4:    # OpDecorate
            if w[i + 2] == 34: sets[w[i + 1]] = w[i + 3]
            if w[i + 2] == 33: bindings[w[i + 1]] = w[i + 3]
            if w[i + 2] == 30: locs[w[i + 1]] = w[i + 3]
        elif op == 59 and n >= 4:    # OpVariable
            storage[w[i + 2]] = w[i + 3]
        elif op == 16 and n >= 3:    # OpExecutionMode
            modes.add(w[i + 2])
        i += n
    return (w[1], {(sets[v], bindings[v]): names.get(v, '') for v in sets if v in bindings},
            {(storage.get(v), l) for v, l in locs.items()}, modes)


def check_same_interface(before, after):
    v0, b0, l0, m0 = interface(before)
    v1, b1, l1, m1 = interface(after)
    _need(v1 >= 0x10300, "the compiled module is older than SPIR-V 1.3")
    _need(set(b1) <= set(b0), f"the compiled module binds something the shader does not: {sorted(set(b1) - set(b0))}")
    # the runtime reads what a binding is from its variable's name
    wrong = sorted(f"{k}: {b0[k]!r} became {b1[k]!r}" for k in b1 if b1[k] != b0[k])
    _need(not wrong, "the compiled module names its bindings differently (" + '; '.join(wrong[:4]) + ")")
    _need(l1 == l0, "the compiled module's inputs and outputs differ")
    _need(m1 == m0, "the compiled module's execution modes differ")


# ---------------------------------------------------------------------------------------------------------------------

def find_tool(given, names):
    if given:
        return given if os.path.isfile(given) else None
    dirs = []
    here = os.path.dirname(os.path.abspath(__file__))
    dirs.append(os.path.join(here, 'bin'))                      # the release package: tools/shaders/bin
    if os.environ.get('VULKAN_SDK'):
        dirs.append(os.path.join(os.environ['VULKAN_SDK'], 'Bin'))
        dirs.append(os.path.join(os.environ['VULKAN_SDK'], 'bin'))
    for d in dirs:
        for n in names:
            # a Windows program only where it can start (the Linux package keeps the Windows zip's bin/*.exe)
            for ext in (('.exe', '') if os.name == 'nt' else ('',)):
                p = os.path.join(d, n + ext)
                if os.path.isfile(p):
                    return p
    for n in names:
        p = shutil.which(n)
        if p:
            return p
    return None


def run(cmd):
    try:
        r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace', timeout=600,
                           creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))
    except (OSError, subprocess.TimeoutExpired) as e:
        raise ToolFail(f"{os.path.basename(cmd[0])} did not run ({e})")
    if r.returncode < 0 or r.returncode >= 0xC0000000:   # killed by a signal (POSIX) or an NTSTATUS crash code (Windows): not a refusal
        raise ToolFail(f"{os.path.basename(cmd[0])} crashed (exit {r.returncode})")
    return r.returncode, r.stdout.strip()


def edit_text(text, edits):
    src = keep_block_names(text.split('\n'))
    notes = []
    for name in edits:
        src, note = EDITS[name](src)
        notes.append(note)
    return '\n'.join(src), notes


def make_module(path, data, edits, cross, glslang, tmp, keep=None, h=''):
    """The edited module's bytes, or raises Skip with the reason."""
    frag, edited, spv = (os.path.join(tmp, n) for n in ('in.frag', 'edited.frag', 'out.spv'))
    for f in (edited, spv):
        if os.path.isfile(f):
            os.remove(f)
    if not os.path.isfile(frag):
        rc, out = run([cross, path, '--version', '450', '--vulkan-semantics', '--output', frag])
        if rc != 0 or not os.path.isfile(frag):
            raise ToolReject(f"spirv-cross could not decompile it: {out.splitlines()[-1] if out else rc}")
    text, notes = edit_text(open(frag, encoding='utf-8').read(), edits)
    open(edited, 'w', encoding='utf-8', newline='\n').write(text)
    rc, out = run([glslang, '-V', '--target-env', 'vulkan1.1', '-S', 'frag', edited, '-o', spv])
    if rc != 0 or not os.path.isfile(spv):
        raise ToolReject(f"glslang could not compile the edited shader: {out.splitlines()[-1] if out else rc}")
    new = open(spv, 'rb').read()
    check_same_interface(data, new)
    if keep:
        shutil.copy(edited, os.path.join(keep, h + '.edited.frag'))
    return new, notes


def verify_status(report, h):
    """(status, detail) of hash h in the verifier's report (hash, status, detail per line), or ('error', why)."""
    try:
        lines = open(report, encoding='utf-8', errors='replace').read().splitlines()
    except OSError as e:
        return 'error', f"no report ({e})"
    for line in lines[1:]:
        f = line.split('\t')
        if len(f) >= 2 and f[0].startswith(h):
            return f[1], f[2] if len(f) > 2 else ''
    return 'error', 'the shader is not in the report'


def verify_exact(verify, spirv_dir, h, module, tmp):
    """Runs the shader verifier: the translated shader (A) against `module` (B), same seeded inputs. (status, detail).
    --finite: the game feeds this shader finite textures and constants; the probes edit skips a probe of weight 0, which the plain
    shader multiplies by 0 (0 x inf = NaN there), so it is exact on finite inputs only (desktop check Dec 7: 11 words NaN vs +inf)."""
    bdir = os.path.join(tmp, 'verify_b')
    os.makedirs(bdir, exist_ok=True)
    with open(os.path.join(bdir, h + '.spv'), 'wb') as f:
        f.write(module)
    res = os.path.join(spirv_dir, 'results.tsv')   # B gets A's row for this shader, so its buffers are matched the same way
    if os.path.isfile(res):
        with open(res, encoding='utf-8', errors='replace') as f, open(os.path.join(bdir, 'results.tsv'), 'w', encoding='utf-8') as o:
            for n, line in enumerate(f):
                if n == 0 or line.startswith(h):
                    o.write(line)
    report = os.path.join(tmp, 'verify.tsv')
    try:
        r = subprocess.run([verify, '--a', spirv_dir, '--b', bdir, '--hashes', h, '--seeds', '8', '--finite', '--out', report],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace', timeout=300,
                           creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))
    except (OSError, subprocess.TimeoutExpired) as e:
        return 'error', f"the shader verifier did not run ({e})"
    status, detail = verify_status(report, h)
    if status == 'error' and r.stdout:
        detail += '; ' + r.stdout.strip().splitlines()[-1]
    return status, detail


def edit_one(h, spirv_dir, out_dir, cross, glslang, allow_untested, keep, edits=None, verify=None):
    edits = edits or TARGETS[h]
    path = os.path.join(spirv_dir, h + '.spv')
    if not os.path.isfile(path):
        return f"{h}: not in this shader cache (nothing to do)"
    data = open(path, 'rb').read()
    sha = hashlib.sha256(data).hexdigest()
    tested = sha in TESTED.get(h, ())
    if 'fake_loops' in edits and tested and sha != _FAKE_LOOPS_SHA and not allow_untested:
        return f"{h}: left alone (fake_loops was read off another translation of this shader); the game uses the translated shader as before."
    checked = ''
    tmp = tempfile.mkdtemp(prefix='lighting_edit_')
    try:
        if not tested and not allow_untested:
            # fake_loops removes loops, and the verifier's loop budget only compares modules with the same loops: it can't be checked
            exact = tuple(e for e in edits if e in EXACT_EDITS and e != 'fake_loops')
            dropped = [e for e in edits if e not in exact]
            why = (f"{h}: left alone. Your translated shader (sha256 {sha[:16]}) is not one this edit was measured on (a translator "
                   f"update changes it)")
            if not verify:
                return why + "; the shader verifier is not here to check the edit on it. The game uses the translated shader as before."
            if not exact:
                return why + "; none of these edits can be checked by the verifier. The game uses the translated shader as before."
            try:
                new, notes = make_module(path, data, exact, cross, glslang, tmp, keep, h)
            except (Skip, ToolReject) as e:
                # on a shader the edit was not measured on, spirv-cross or glslang refusing it most likely means the edit does not fit
                # (it would fail the same way every run), so it is left alone; a tool that did not run (ToolFail) is retried
                return why + f"; the edit does not fit it ({e}). The game uses the translated shader as before."
            print(f"lighting shader edit: {h}: checking the edit on your translated shader with the shader verifier (up to 5 minutes)", flush=True)
            status, detail = verify_exact(verify, spirv_dir, h, new, tmp)
            if status == 'error':
                raise ToolFail(f"the shader verifier did not give a result ({detail})")
            if status != 'pass':
                return why + f"; the shader verifier did not pass the exact edits ({status}: {detail}). The game uses the translated shader as before."
            # only the module the verifier checked is written: edits it can't check (sun_shadows, fake_loops) wait for a review
            checked = f"exact edits ({', '.join(exact)}) checked identical by the shader verifier: {detail}" + \
                      (f"; not applied (not checkable): {', '.join(dropped)}" if dropped else '')
            edits = exact
        else:
            try:
                new, notes = make_module(path, data, edits, cross, glslang, tmp, keep, h)
            except Skip as e:
                return f"{h}: left alone ({e}); the game uses the translated shader as before."
        os.makedirs(out_dir, exist_ok=True)
        dst = os.path.join(out_dir, h + '.spv')
        with open(dst + '.tmp', 'wb') as f:
            f.write(new)
        os.replace(dst + '.tmp', dst)
        how = '' if tested else (f" ({checked})" if checked else ' (a shader this edit was not measured on: --allow-untested)')
        return (f"{h}: edited ({'; '.join(notes)}). {len(data) // 4} words in, {len(new) // 4} out{how}",
                sha, hashlib.sha256(new).hexdigest(), checked, list(edits))
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def self_test():
    """The two edits on a small made-up shader body (no game code): checks the shape of what they write."""
    def tap(i, form):
        ox, oy = math.cos(i * 2.4) * (0.2 + 0.03 * i), math.sin(i * 2.4) * (0.2 + 0.03 * i)
        a = [f"    precise float _9{i:02d}0 = _20 * {oy!r};", f"    precise float _9{i:02d}1 = _21 * {oy!r};"]
        uv = f"vec2(fma(fma(_21, {ox!r}, -_9{i:02d}0), _30, _31), fma(fma(_20, {ox!r}, _9{i:02d}1), _30, _32))"
        if form == 'a':
            return a + [f"    bool _5{i:02d} = texture(fp_t_cb7_E, {uv}).x >= _33;", f"    int _6{i:02d} = _5{i:02d} ? 1 : 0;"]
        return a + [f"    int _6{i:02d} = 1;", f"    if (!(texture(fp_t_cb7_E, {uv}).x >= _33))", "    {", f"        _6{i:02d} = 0;", "    }"]
    src = ["void main()", "{", "    float _20 = 0.5;", "    float _21 = 0.25;", "    float _30 = 0.01;", "    float _31 = 0.5;", "    float _32 = 0.5;", "    float _33 = 0.5;"]
    for i in range(25):
        src += tap(i, 'a' if i in (0, 20) else 'b')
    src += ["    float _700 = float(" + ' + '.join(f"_6{i:02d}" for i in range(25)) + ") * 0.04;", "}"]
    out, note = edit_sun_shadows(src)
    text = '\n'.join(out)
    assert note.startswith("1 shadow filter(s) of 25 samples"), note
    assert text.count('texture(fp_t_cb7_E') == 25 + SUN_PROBES, text.count('texture(fp_t_cb7_E')
    assert 'if (sh1_mixed)' in text and text.count('sh1_lit') >= 25
    assert text.index('int _600;') < text.index('if (sh1_mixed)')          # declarations moved out of the branch
    assert sum(l.count('{') - l.count('}') for l in out) == 0

    w, new, old = '_2220', ('_2302', '_2304', '_2306', '_2308', '_2310', '_2312'), ('_2140', '_2142', '_2144', '_2146', '_2148', '_2150')
    body = ["    float _2220 = _1;", "    float _2224 = _2;", "    float _2232 = _2224;", "    if (!(!_2198))", "    {", "        _2232 = _3;", "    }",
            "    vec3 _2286 = textureLod(samplerCube(a, s), vec3(_2232), 0.0).xyz;", "    vec3 _2294 = textureLod(samplerCube(b, s), vec3(_2232), 1.0).xyz;"]
    for k, (n_, o_) in enumerate(zip(new, old)):
        body.append(f"    {'' if n_ in ('_2302', '_2308') else 'float '}{n_} = fma({w}, log2(max(_2286.x, 0.001)), {o_});")
    out, note = edit_probes(["void main()", "{"] + body + ["}"])
    text = '\n'.join(out)
    assert 'if (_2220 > 0.0)' in text and '_2312 = _2150;' in text and text.count('textureLod(') == 2
    assert text.index('vec3 _2286;') < text.index('if (_2220 > 0.0)')
    try:
        edit_probes(["void main()", "{"] + body + ["    float _9000 = _2232;", "}"])
        raise AssertionError("a value the skipped lines set is read later, and the edit was made")
    except Skip:
        pass
    # lines that may not be skipped: control flow, writes outside the block, partial writes, a value the next round reads
    for bad in ("break;", "discard;", "fp_out0.x = _1;", "imageStore(img, ivec2(0), vec4(_1));", "_77 = imageAtomicAdd(img, ivec2(0), 1);",
                "fp_s0._m0[1] = 2u;", "_77[0] = _3;", "_77.x = _3;", "_77 += _3;", "_77_copy = _3;", "_77 = _3;", "_2220 = _3;", "_2140 = _3;",
                "_77 = modf(_5, _80);", "_77 = _200(_5);", "_77 = _80 = _5;", "_79 = _80++;", "_79 = _80=_5;", "_79 = _80 += _5;", "_79 = dFdx(_5);", "_79 = texture(a, vec2(_5)).x;", "_2302 = _3;"):
        try:
            edit_probes(["void main()", "{", "    float _78 = _77;"] + body[:6] + ["        " + bad] + body[6:] + ["}"])
            raise AssertionError(f"the edit skips `{bad}`")
        except Skip:
            pass
    # the box test sets three values, all given a start value each round before it: edited. Given one only before the loop, or read
    # by the next round: refused
    three = [body[0], "    float _2226 = _4;", "    float _2228 = _5;"] + body[1:6] + ["        _2226 = _6;", "        _2228 = _7;"] + body[6:7] \
        + ["    vec2 _2266 = vec2(_2226, _2228);"] + body[7:]
    loop = lambda before, lines: ["void main()", "{", "    float _1 = 0.5;"] + before + ["    for (;;)", "    {"] + ["    " + l for l in lines] + ["    }", "}"]
    assert any('if (_2220 > 0.0)' in l for l in edit_probes(loop([], three))[0])
    at = three.index("    }") + 1
    put = lambda k, *lines: three[:k] + list(lines) + three[k:]
    far = ["    float _80;"]                 # no start value: fine when the block always sets it first
    assert any('if (_2220 > 0.0)' in l for l in edit_probes(loop(far, put(at, "    _80 = _81;", "    float _90 = _80;")))[0])
    for ls in (loop(far, put(at, "    if (_52)", "    {", "        _80 = _81;", "    }", "    float _90 = _80;")), loop(far, put(at, "    float _90 = _80;", "    _80 = _81;")),
               loop([], ["    if (_52)", "    {"] + ["    " + l for l in three[:-6]] + ["    }", "    if (_53)", "    {"] + ["    " + l for l in three[-6:]] + ["    }"]),
               loop([], put(len(three) - 1, "    _2302 = _2302 * 2.0;")),
               loop([three[1]], three[:1] + three[2:]), loop([], three[:1] + ["    float _79 = _2226;"] + three[1:])):
        try:
            edit_probes(ls)
            raise AssertionError("a value kept from the last round of the loop or a changed sum, and the edit was made")
        except Skip:
            pass
    # an earlier copy + test before the weight's last sum, and a second group of six sums after the loop, change nothing
    pre = ["    float _2100 = _1;", "    if (_4)", "    {", "        _2100 = _5;", "    }"]
    more = [f"    float _24{k}0 = fma(_2346, log2(_7), _25{k}0);" for k in range(6)]
    around = edit_probes(["void main()", "{", body[0]] + pre + body[1:] + more + ["}"])[0]
    assert around == ["void main()", "{", body[0]] + pre + out[3:-1] + more + ["}"]
    # the same shader with every id moved gives the same edit with the ids moved
    move = lambda ls: [re.sub(r'\b_(\d{4})\b', lambda m: f"_{int(m.group(1)) + 320}", l) for l in ls]
    assert edit_probes(move(["void main()", "{"] + body + ["}"]))[0] == move(out)
    try:
        edit_probes(["void main()", "{", "}"])
        raise AssertionError("an unknown shader was edited")
    except Skip:
        pass
    blk = ["layout(set = 0, binding = 0, std140) uniform support_buffer", "{", "    float _m5[73];", "} support_buffer_1;", "",
           "layout(set = 1, binding = 16, std430) buffer fp_s0", "{", "    uint _m0[];", "} fp_s0_1;", "",
           "void main()", "{", "    float a = support_buffer_1._m5[0] + float(fp_s0_1._m0[1]);", "}"]
    text = '\n'.join(keep_block_names(blk))
    assert "uniform support_buffer_t" in text and "} support_buffer;" in text and "support_buffer._m5[0]" in text and "fp_s0._m0[1]" in text and "_1." not in text, text
    # fake_loops on a made-up skeleton with the four loop ends
    def loop(close, ind, inner, brk=False, tail=2):
        i = ' ' * ind
        b = [f"{i}do", f"{i}{{", f"{i}    if (!_1)", f"{i}    {{", f"{i}        _9 = 1.0;", f"{i}    }}", f"{i}    else", f"{i}    {{"] + inner
        if brk:
            b += [f"{i}        if (_8)", f"{i}        {{", f"{i}            break;", f"{i}        }}"]
        b += [f"{i}    }}"]
        for k in range(tail):
            b += [f"{i}    if (_7{k})", f"{i}    {{", f"{i}        continue;", f"{i}    }}"]
        return b + [f"{i}{close}"]
    sk = (loop('} while ((_544 || _542) || _540);', 8, ["            _5 = 2.0;"])
          + loop('} while ((_896 || _894) || _892);', 8, ["            _6 = 3.0;"])
          + ["        do", "        {"] + loop('} while ((_1484 || _1482) || _1480);', 12, ["                _4 = 4.0;"], brk=True)
          + ["        } while (true);"])
    src = ["void main()", "{"] + loop('} while (_534);', 4, sk, tail=0) + ["}"]
    out, note = edit_fake_loops(src)
    text = '\n'.join(out)
    assert note.startswith("4 dispatch loops"), note
    assert text.count('do') == 1 and 'else' not in text and 'continue;' not in text and 'break;' not in text, text
    assert '} while (true);' in text
    tmpd = tempfile.mkdtemp(prefix='lighting_edit_test_')
    try:
        rep = os.path.join(tmpd, 'v.tsv')
        open(rep, 'w').write("hash\tstatus\tdetail\n6385c299b541c5be\tpass\t8 seeds, 4096 output words written\n")
        assert verify_status(rep, '6385c299b541c5be') == ('pass', '8 seeds, 4096 output words written')
        assert verify_status(rep, 'ee541a5d')[0] == 'error'
        assert verify_status(os.path.join(tmpd, 'none.tsv'), 'x')[0] == 'error'
    finally:
        shutil.rmtree(tmpd, ignore_errors=True)
    assert set(EXACT_EDITS) <= set(EDITS) and 'sun_shadows' not in EXACT_EDITS
    print("lighting_edit self-test: ok")


def main():
    ap = argparse.ArgumentParser(description="Set up's lighting shader step")
    ap.add_argument('--spirv', help="the shader cache's spirv folder (holds <hash>.spv)")
    ap.add_argument('--out', help="where the edited modules go (the runtime reads <shader cache>/edited)")
    ap.add_argument('--spirv-cross', dest='cross')
    ap.add_argument('--glslang')
    ap.add_argument('--verify', help="nxrt_shader_verify (default: tools/shaders/bin, the folder of this script, PATH): checks the edit on a "
                                     "translation it was not measured on")
    ap.add_argument('--allow-untested', action='store_true', help="also edit a module whose SHA-256 is not in TESTED (for developers)")
    ap.add_argument('--keep', help="folder to keep the edited GLSL in (for developers; it is derived from the game's shader, do not share it)")
    ap.add_argument('--edits', help="comma list of edits instead of the default (" + ', '.join(EDITS) + "; for A/B tests)")
    ap.add_argument('--self-test', action='store_true')
    a = ap.parse_args()
    if a.self_test:
        self_test()
        return 0
    if not a.spirv or not a.out:
        ap.error("--spirv and --out are needed")
    # an edit from an earlier Set up goes first, before anything can stop this run (a missing tool, the launcher closed during the
    # check): the runtime takes <out>/<hash>.spv by name, so a stale edit of an older translation must not stay behind
    for h in TARGETS:
        stale = os.path.join(a.out, h + '.spv')
        if os.path.isfile(stale):
            os.remove(stale)
    cross = find_tool(a.cross, ('spirv-cross',))
    glslang = find_tool(a.glslang, ('glslang', 'glslangValidator'))
    if not cross or not glslang:
        why = (' and '.join(n for n, t in (('spirv-cross', cross), ('glslang', glslang)) if not t)
               + " not found (tools/shaders/bin, the Vulkan SDK's Bin folder, or PATH)")
        print(f"lighting shader edit: {why}. The game uses the translated shader.")
        # a package ships both, so a missing one was most likely quarantined or deleted: retried, like a tool that did not run
        write_report(a.out, {}, {}, {h: why for h in TARGETS})
        print("@error The lighting edit tool could not run: " + why, flush=True)
        return EXIT_RETRY
    edits = None
    if a.edits:
        edits = tuple(e.strip() for e in a.edits.split(',') if e.strip())
        bad = [e for e in edits if e not in EDITS]
        if bad:
            ap.error("unknown edit(s): " + ', '.join(bad))
    verify = find_tool(a.verify, ('nxrt_shader_verify',))
    if a.keep:
        os.makedirs(a.keep, exist_ok=True)
    done, left, failed = {}, {}, {}
    for h in TARGETS:
        try:
            r = edit_one(h, a.spirv, a.out, cross, glslang, a.allow_untested, a.keep, edits, verify)
        except ToolFail as e:
            print(f"lighting shader edit: {h}: not edited: {e}. The game uses the translated shader.")
            failed[h] = str(e)
            continue
        if isinstance(r, tuple):
            print("lighting shader edit: " + r[0])
            done[h] = {"input_sha256": r[1], "output_sha256": r[2], "edits": r[4]}
            if r[3]:
                done[h]["verified"] = r[3]
        else:
            print("lighting shader edit: " + r)
            if 'left alone' in r:
                left[h] = r
    write_report(a.out, done, left, failed)
    if failed:
        print("@error The lighting edit tool failed on " + ', '.join(failed) + " (" + next(iter(failed.values())) + ")", flush=True)
        return EXIT_RETRY
    return 0


def write_report(out, done, left, failed):
    """<out>/edit.json: what was edited (with the module hashes), what was left alone, and what a tool failed on, and why."""
    os.makedirs(out, exist_ok=True)
    with open(os.path.join(out, 'edit.json'), 'w', encoding='utf-8') as f:
        json.dump({"tool_version": TOOL_VERSION, "shaders": done, "left_alone": left, "failed": failed}, f, indent=1)


if __name__ == '__main__':
    sys.exit(main())
