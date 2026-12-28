#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Replay the Metal compiler's .plan/.spans pairs through the arm64 simulator."""
import ctypes as ct
from collections import Counter
from pathlib import Path
import struct
import sys


class Arg(ct.Structure):
    _fields_ = [('ptr', ct.c_void_p), ('size', ct.c_uint32)]


def invoke(fn, method, inputs, outputs):
    buffers = inputs + outputs
    args = (Arg * len(buffers))(*(Arg(ct.addressof(x), ct.sizeof(x)) for x in buffers))
    rc = fn(0, method << 24 | len(inputs) << 16 | len(outputs) << 8, args)
    if rc:
        raise ValueError(f'method {method}: DSP status {rc}')


def replay(fn, source, references):
    data = bytearray(source.read_bytes())
    magic, version, nt, no, arena, flags, _, _ = struct.unpack_from('<8I', data)
    if (magic, version) != (0x58314752, 1) or len(data) != 32 + nt*32 + no*68 or not 0 < no <= 2048:
        raise ValueError(f'{source.name}: invalid graph')
    spans = [tuple(map(int, s.split())) for s in source.with_suffix('.spans').read_text().splitlines()]
    if not spans or len(spans) > 15 or any(use not in (1, 2, 4, 8) or offset < 0 or size < 1 or
                              offset + size > 64 << 20 for use, offset, size in spans):
        raise ValueError(f'{source.name}: invalid span')
    region = ct.create_string_buffer(max(at+size for _, at, size in spans))
    tensors = list(struct.iter_unpack('<HH7I', data[32:32+nt*32]))
    used = {ext for loc, _, ext, *_ in tensors if not loc}
    if not used.issubset(range(1, len(spans) + 1)):
        raise ValueError(f'{source.name}: invalid tensor reference')
    inputs, outputs, index = [], [], {}
    for writable in (False, True):
        for number, (use, offset, size) in enumerate(spans, 1):
            if (use in (2, 8)) != writable or (use == 8 and number not in used):
                continue
            view = (ct.c_uint8 * size).from_buffer(region, offset)
            if not writable:
                path = source.with_suffix(f'.{number}.bin')
                with path.open('rb') as f:
                    if f.readinto(view) != size or f.read(1):
                        raise ValueError(f'{path.name}: span length mismatch')
            (outputs if writable else inputs).append(view)
            index[number] = len(inputs) + len(outputs)
    for i, (loc, _, ext, *_) in enumerate(tensors):
        if not loc:
            struct.pack_into('<I', data, 32+i*32+4, index[ext])
    ops = list(struct.iter_unpack('<10H12I', data[32+nt*32:]))
    detail = (ct.c_uint32 * (2 + 3*no))()
    invoke(fn, 11, [ct.c_uint32(1)], [])
    invoke(fn, 10, [(ct.c_uint8 * len(data)).from_buffer(data)] + inputs, outputs)
    invoke(fn, 11, [ct.c_uint32(3)], [detail])
    if detail[0] != no or sum(detail[4::3]) != detail[1]:
        raise ValueError(f'{source.name}: inconsistent profile')
    result = []
    for i, op in enumerate(ops):
        opcode, backend, us = detail[2+i*3:5+i*3]
        if opcode != op[0] or backend != 3:
            raise ValueError(f'{source.name} op {i}: bad host profile')
        result.append((us, op, tensors))
    if references:
        for number, (use, offset, size) in enumerate(spans, 1):
            if use != 2:
                continue
            path = references / f'{source.stem}.{number}.ref'
            try:
                with path.open('xb') as output:
                    output.write(region[offset:offset+size])
            except FileExistsError:
                continue  # independent references are never simulator output
    return result


def shape(op, tensors):
    code, p = op[0], op[10:]
    if code == 1:
        return 'gemm', 1, *p[:3]
    if code == 3:
        batch, ci, _, _, co, kh, kw = p[:7]
        groups = p[11] or 1
        h, w = tensors[op[8]][-2:]
        return f'conv{kh}x{kw}', batch*groups, co//groups, h*w, kh*kw*ci//groups
    if code == 4:
        return 'dw3', p[0]*(p[7] or 1), 1, p[5]*p[6], 9
    return {8:'softmax', 9:'pool', 10:'resize', 11:'concat', 12:'copy', 13:'transpose',
            20:'pad'}.get(code, f'op{code}'), 0, 0, 0, 0


def ceildiv(x, n):
    return (x+n-1)//n


def cascades(rows, hmx):
    """Map the Metal allocator's equal-base, stride-one chains to VTCM windows."""
    windows = {}
    for i, (_, op, ts) in enumerate(rows):
        if op[9] not in (0xc002, 0xc003):
            continue
        pre = op[9] & 1
        end = i+pre+1
        if end >= len(rows):
            continue
        x, out = ts[op[4]], ts[rows[end][1][8]]
        dw = rows[i+pre][1][10:]
        if x[2:4] != out[2:4] or dw[3:5] != (1, 1) or x[-2:] != out[-2:]:
            continue
        c, h, w = x[-3:]
        # Model a nominal 1536 KiB workspace, before grant rounding.
        cap = (1536-(512 if hmx else 192))*1024//2
        band = min(32, h)
        while band and ((pre*(band+2)+band)*dw[0]+(band+3)*c)*w > cap:
            band -= 1
        if band:
            for j in range(i, end+1):
                windows[j] = (j == i, j == end, band, pre and i == j)
    return windows


def estimate(op, ts, window, arena):
    """Issue model, not wall time. Count operand bytes before caches."""
    name, groups, m, n, k = shape(op, ts)
    src, out = ts[op[4]], ts[op[8]]
    p = op[10:]
    # Tally external/VTCM operand streams separately for the two backends.
    hv, hm = [0, 0], [0, 0]
    first, last, band, halo = window or (False, False, 0, False)
    src_loc = 1 if window else src[0]
    out_loc = 1 if window and not last else out[0]
    if first:
        edges = ceildiv(src[-2], band)-1
        copy = src[4]+2*src[-1]*src[-3]*edges
        for mem in (hv, hm):
            mem[src[0]] += copy
            mem[1] += copy+4*src[-1]*src[-3]*edges
    products = 0
    if name in ('gemm', 'conv1x1'):
        a, b = (src, ts[op[5]]) if name == 'gemm' else (ts[op[5]], src)
        a_loc, b_loc = (src_loc, b[0]) if name == 'gemm' else (a[0], src_loc)
        chunks = [n]
        if band:
            h, w = out[-2:]
            chunks = [(min(band,h-y)+int(halo and y>0)+int(halo and y+band<h))*w
                      for y in range(0,h,band)]
        vectors, cycles = 0, 0
        for size in chunks:
            cols = ceildiv(size,64)
            fast = m%4 == 0 and k <= (256 if window else 2048)
            row_groups = (1 if cols >= 6 else ceildiv(m,32)) if fast else ceildiv(m,4)
            jobs = cols*row_groups
            v = cols*m*k
            vectors += v
            # LLVM 23: two K steps x four rows per steady-state inner loop.
            packets = 34 if fast else 40
            cycles += ceildiv(jobs,6)*ceildiv(v*packets,8*jobs)
            hv[a_loc] += 2*m*k*cols
            hv[b_loc] += 2*size*k*row_groups
            hv[out_loc] += 2*m*size
            hv[1] += 128*cols*k*(row_groups+ceildiv(m,4))
            mt, nt, kt = ceildiv(m,32), ceildiv(size,32), ceildiv(k,32)
            # Adaptive GEMM grant, 512 KiB for a pointwise cascade.
            slots = (256 if window else 768)-1
            if name == 'gemm' and min(m,n,k) >= 512:
                slots = max(slots, ((6 << 20)-arena)//2048-1)
            mb = min(mt, 16, (slots-kt)//(kt+1))
            while mb>1 and (slots-mb*kt)//(kt+mb)<min(nt,mb):
                mb -= 1
            panels = ceildiv(mt,max(1,mb))
            products += mt*nt*kt
            hm[a_loc] += 2*m*k
            hm[b_loc] += 2*size*k*panels
            hm[out_loc] += 2*m*size
            hm[1] += 2048*(mt*kt+panels*nt*kt+2*mt*nt*kt+2*mt*nt)
    elif name == 'dw3':
        c, h, w, stride, pad, oh, ow = p[:7]
        valid = sum(0 <= y*stride+dy-pad < h for y in range(oh) for dy in range(3))
        groups64 = ceildiv(ow,64)
        vectors = c*valid*groups64*3
        strip = stride == pad == 1 and h == oh and w == ow and w % 64 == 0
        # Count the two halo steps on every strip; the general case
        # estimates three tap MACs plus row preparation.
        if strip:
            bands = ceildiv(oh,band) if band else 1
            steps = oh+2*bands
            vectors = c*groups64*steps*9
            cycles = ceildiv(c*groups64,6)*steps*55
        else:
            cycles = ceildiv(c*oh,6)*ceildiv(34*valid*groups64,oh)
        for mem, lanes in ((hv,64), (hm,32)):
            width = sum(min(w,x*stride+stride*(min(ow-x,lanes)-1)+3-pad)-max(0,x*stride-pad)
                        for x in range(0,ow,lanes))
            if strip and lanes == 64:
                mem[src_loc] += 128*c*(steps-2)*(3*groups64-2)
            else:
                mem[src_loc] += 2*c*valid*width
            mem[out_loc] += out[4]
        hv[ts[op[5]][0]] += c*groups64*bands*18 if strip else 2*vectors
        hm[ts[op[5]][0]] += c*18
        products = ceildiv(c,3)*oh*ceildiv(ow,32)
        hm[1] += 2048*(ceildiv(c,3)+4*products)+128*ceildiv(c,2)*oh*ceildiv(ow,32)
    elif name == 'conv3x3':
        cols = ceildiv(n,64)
        vectors = m*k*cols
        # The seven stems use one RGB panel per 64 spatial positions.
        cycles = ceildiv(cols,6)*(ceildiv(m*k*34,8)+9*32)
        footprint = 2*cols*9*(63*p[8]+3)
        hv[src_loc] += footprint
        hv[ts[op[5]][0]] += 2*m*k
        hv[out_loc] += out[4]
        hv[1] += 128*cols*(1+ceildiv(m,4))*k + 2*m*k*(1+cols)
        products = ceildiv(m,32)*ceildiv(n,32)*ceildiv(k,32)
        hm[src_loc] += footprint
        hm[ts[op[5]][0]] += 2*m*k
        hm[out_loc] += out[4]
        hm[1] += 2048*(ceildiv(m,32)*ceildiv(k,32)+4*products)+2*m*n
    else:
        vectors = ceildiv(out[4],128)
        # Image kernels: output vectors, not MAC vectors. These are
        # explicit scheduling assumptions, not machine throughput data.
        scale = p[6]//p[4] if name == 'resize' else 0
        # Vertical interpolation once per full source vector; fused
        # horizontal phases reuse the previous and following vectors.
        packets = {'copy':2,'concat':2,'pad':12,'transpose':16,
                   'softmax':100,'resize':42 if scale==2 else 32,'pool':12}
        if name == 'pool':
            vectors = ceildiv(src[4],128)
        single = name in ('concat','copy') and out[4] < 65536
        if name not in packets:
            return None
        cycles = ceildiv(vectors,1 if single else 6)*packets[name]
        if name == 'resize':
            if (op[1] or p[0] or p[7] or scale not in (2, 4) or
                    p[6] != scale*p[4] or p[5] != scale*p[3]):
                return None
            cycles += ceildiv(p[1]*p[2]*p[5],6)*31
        for tid in op[4:4+op[3]]:
            t = ts[tid]
            hv[t[0]] += 2*out[4]//scale if name == 'resize' else t[4]*(2 if name == 'softmax' else 1)
        hv[out_loc] += out[4]
        hm = hv[:]
    return vectors, cycles, hv, products, hm


def main():
    if len(sys.argv) not in (3, 4):
        sys.exit('usage: profile-plans.py HOST_DYLIB PLAN_DIRECTORY [REFERENCE_DIRECTORY]')
    references = Path(sys.argv[3]) if len(sys.argv) == 4 else None
    if references:
        references.mkdir(parents=True, exist_ok=True)
    fn = ct.CDLL(sys.argv[1]).opd_npu_skel_handle_invoke
    fn.argtypes = (ct.c_uint64, ct.c_uint32, ct.POINTER(Arg))
    fn.restype = ct.c_int
    files = sorted(Path(sys.argv[2]).glob('*.plan'))
    if not files:
        sys.exit('No .plan files')
    time, work, counts = Counter(), Counter(), Counter()
    issued, tiles = Counter(), Counter()
    unavailable = set()
    print('Host: measured method 11, exported inputs and constants. V81: estimated issues and operand bytes.')
    print('V = 64-lane MAC vectors for matrix ops; 128-byte streams otherwise. Forced HMX: tiles * measured pcycles/tile + staging. Auto selects HVX for DW3.')
    print('  id opcode     host_us          MAC            V   V/cycle  HVX_cycles     HVX_DDR_B    HVX_VTCM_B  HMX_tiles    HMX_DDR_B   HMX_VTCM_B')
    for path in files:
        rows = replay(fn, path, references)
        windows = cascades(rows, False)
        matrix_windows = cascades(rows, True)
        arena = struct.unpack_from('<I', path.read_bytes(), 16)[0]
        print(f'{path.stem}: {len(rows)} ops, host_us={sum(row[0] for row in rows)}, '
              f'cascade_groups={sum(w[0] for w in windows.values())}')
        for i, (us, op, ts) in enumerate(rows):
            name, groups, m, n, k = shape(op, ts)
            mac = groups*m*n*k
            time[name] += us
            work[name] += mac
            counts[name] += 1
            cost = estimate(op, ts, windows.get(i), arena)
            if cost is None:
                unavailable.add(name)
                print(f'  {i:2} {name:10} {us:8}  estimate unavailable')
                continue
            v, cyc, hv, products, hm = cost
            if windows.get(i) != matrix_windows.get(i):
                _, _, _, products, hm = estimate(op, ts, matrix_windows.get(i), arena)
            issued[name] += cyc
            tiles[name] += products
            print(f'  {i:2} {name:10} {us:8} {mac:12} {v:12} {v/cyc:9.3f} {cyc:11} '
                  f'{hv[0]:13} {hv[1]:13} {products:10} {hm[0]:12} {hm[1]:12}')
    for name, us in time.most_common():
        if name in unavailable:
            print(f'TOTAL {name:10} ops={counts[name]} host_us={us} estimate unavailable')
            continue
        print(f'TOTAL {name:10} ops={counts[name]} host_us={us} MAC={work[name]} '
              f'HVX_issue_cycles={issued[name]} HMX_tiles={tiles[name]}')


if __name__ == '__main__':
    main()
