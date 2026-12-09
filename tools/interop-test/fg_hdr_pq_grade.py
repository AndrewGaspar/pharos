#!/usr/bin/env python3
"""Verify a captured NGX boundary against the successful physical mono HDR interval."""
import argparse
import hashlib
import json
from pathlib import Path

import numpy as np

TO2020 = np.array([[.627404,.329283,.043313],[.069097,.919540,.011362],[.016391,.088013,.895595]])
TO709 = np.array([[1.660491,-.587641,-.072850],[-.124550,1.132900,-.008349],[-.018151,-.100579,1.118730]])
LUMA = np.array([.2126,.7152,.0722])
M1, M2 = 2610 / 16384, 2523 / 32
C1, C2, C3 = 3424 / 4096, 2413 / 128, 2392 / 128


def encode(rgb):
    v = np.clip(rgb @ TO2020.T / 10000, 0, 1) ** M1
    return np.rint(1023 * ((C1 + C2 * v) / (1 + C3 * v)) ** M2).astype('int16')


def channels(words):
    return np.stack([(words >> n) & 1023 for n in (0, 10, 20)], axis=-1).astype('int16')


def decode(words):
    p = (channels(words) / 1023) ** (1 / M2)
    return (10000 * (np.maximum(p - C1, 0) / (C2 - C3 * p)) ** (1 / M1)) @ TO709.T


def verify(ok, message):
    if not ok:
        raise ValueError(message)


def raw(path, sha, shape, dtype):
    verify(path.stat().st_size == int(np.prod(shape)) * np.dtype(dtype).itemsize, f'size {path.name}')
    with path.open('rb') as f:
        verify(hashlib.file_digest(f, 'sha256').hexdigest() == sha, f'hash {path.name}')
    return np.memmap(path, dtype, 'r', shape=shape)


def grade(directory):
    group = json.loads((directory / 'manifest.json').read_text())
    boundary = json.loads((directory / 'boundary.json').read_text())
    w, h = boundary['width'], boundary['height']
    m = group['multiplier']
    verify(2 <= m <= 6 and w > 0 and h > 0 and w*h*(8*(m+1)+32+4*(m-1)) <= 224*1024**2, 'budget')
    frames = group['frames']
    verify(len(frames) == m+1 and boundary['version'] == 1 and boundary['ngx_color_buffers_hdr'] == 1, 'header')
    samples = {}
    expected = {(i, role) for i in (0, m) for role in ('linear_world','ngx_backbuffer','ngx_hudless')}
    expected.update((i, 'ngx_output') for i in range(1, m))
    verify(len(boundary['surfaces']) == len(expected), 'boundary count')
    for i, f in enumerate(frames):
        idx = 0 if i in (0, m) else i
        verify(f['result'] == 'S_OK' and f['kind'] == ('G' if idx else 'R') and f['index'] == idx and
               f['serial'] == group['serial'] - (i == 0) and f['swapchain_epoch'] == group['swapchain_epoch'] == boundary['epoch'] and
               f['present_seq'] == frames[0]['present_seq'] + i and f['carrier_frame'] == frames[0]['carrier_frame'] + (i != 0) and
               f['hud_path'] == frames[0]['hud_path'] and f['hud_path'] in ('spatial_native', 'output_mirror') and
               (i == 0 or f['multiplier'] == m), f'physical leg {i}')
        verify(f['capture'] == f'{i}.json', 'physical sidecar name')
        meta = json.loads((directory/f['capture']).read_text())
        verify((meta['width'],meta['height'],meta['dxgi_format'],meta['dxgi_color_space'],meta['row_bytes']) == (w,h,10,1,w*8), 'scRGB')
        samples[i, 'physical'] = raw(directory/f'{i}.raw', f['sha256'], (h,w,4), '<f2')
    for s in boundary['surfaces']:
        i, role = s['leg'], s['role']
        key = (i, role)
        verify(key in expected, 'missing or duplicated boundary role')
        expected.remove(key)
        verify(s['serial'] == frames[i]['serial'] and s['present_seq'] == frames[i]['present_seq'] and
               s['index'] == frames[i]['index'] and s['file'] == f'{i}-{role}.raw', 'boundary stamp')
        linear = role == 'linear_world'
        verify(s['dxgi_format'] == (10 if linear else 24), 'boundary format')
        samples[key] = raw(directory/s['file'], s['sha256'], (h,w,4) if linear else (h,w), '<f2' if linear else '<u4')
    # Row strips avoid expanding an entire 4K RGB image to float64 at once.
    errors = []
    for i in (0, m):
        world, pq = samples[i, 'linear_world'], samples[i,'ngx_backbuffer']
        verify(np.array_equal(pq, samples[i,'ngx_hudless']), f'two NGX inputs differ on leg {i}')
        worst = 0
        for y in range(0, h, 32):
            roi = np.s_[y:y+32, :]
            fp = world[roi].astype('float32')
            verify(np.isfinite(fp).all(), 'nonfinite input')
            worst = max(worst, int(np.abs(channels(pq[roi]) - encode(fp[:,:,:3]*80)).max()))
            verify(np.array_equal((pq[roi] >> 30), np.rint(np.clip(fp[:,:,3],0,1)*3)), 'input alpha quantization')
        errors.append(worst)
    verify(max(errors) <= 1, f'linear to PQ encode misses by {max(errors)} codes')
    result = dict(encoder_max_code_errors=errors, chart=boundary['chart'], patches=[], passed=True,
                  common_inputs_byte_identical=True, multiplier=m,
                  scope='synthetic chart transfer' if boundary['chart'] else 'boundary integrity; scene parity requires qualified physical scene grade')
    if not boundary['chart']:
        # Fixed supports use both real endpoints only. This metric classifies the stage of any
        # deficit, but cannot distinguish scene animation or optical flow from the interpolator.
        core = []
        broad = False
        n_bright = n_stable = 0
        energies = np.zeros((m-1,4))
        for y in range(0,h,32):
            v = np.s_[y:y+32,:]
            a,b = [samples[i,'linear_world'][v][:,:,:3].astype('float32') @ LUMA * 80 for i in (0,m)]
            clear = np.ones(a.shape, bool)
            for i in (0,m):
                diff = samples[i,'physical'][v][:,:,:3].astype('float32') - samples[i,'linear_world'][v][:,:,:3].astype('float32')
                clear &= np.max(np.abs(diff),axis=-1)*80 < 1.5
            candidates = clear & (a>203) & (b>203)
            stable = candidates & (abs(a-b) <= np.maximum(2,.03*(a+b)*.5))
            n_bright += int(candidates.sum())
            n_stable += int(stable.sum())
            if stable.any():
                prev,cur = [decode(samples[i,'ngx_backbuffer'][v][stable]) @ LUMA for i in (0,m)]
                for i in range(1,m):
                    ideal = ((m-i)*prev + i*cur)/m
                    g = decode(samples[i,'ngx_output'][v][stable]) @ LUMA
                    physical = samples[i,'physical'][v][:,:,:3][stable].astype('float32') @ LUMA * 80
                    energies[i-1] += [ideal.sum(),g.sum(),physical.sum(),abs(g-physical).sum()]
            if not broad:
                bright = np.argwhere((a+b)*.5 > 310)
                broad = len(core) + len(bright) >= 20_000
                if not broad: core.extend((int(xx),int(yy+y)) for yy,xx in bright)
        result['natural_control'] = dict(endpoints_above_white=n_bright, stable=n_stable,
            has_enough_stable_points=n_stable>=64 and n_stable>=.5*n_bright,
            per_generated=[dict(raw_ngx_over_endpoint=float(g/q),physical_over_endpoint=float(p/q),
                mean_abs_physical_minus_decoded_ngx_nits=float(d/n_stable)) for q,g,p,d in energies if q>0])
        if broad:
            result['note'] = 'Broad bright surface; use an independently selected static ROI for parity.'
            return result
        remaining = set(core)
        groups = []
        while remaining:
            points = [remaining.pop()]
            for x,y in points:
                for dx in range(-4,5):
                    for dy in range(-4,5):
                        q = x+dx, y+dy
                        if q in remaining:
                            remaining.remove(q)
                            points.append(q)
            groups.append(points)
        for pts in sorted(groups,key=len,reverse=True)[:12]:
            x,y=np.median(pts,axis=0).astype(int)
            v=np.s_[max(0,y-8):y+9,max(0,x-8):x+9]
            input_nits=[decode(samples[i,'ngx_backbuffer'][v]) @ LUMA for i in (0,m)]
            output_nits=[decode(samples[i,'ngx_output'][v]) @ LUMA for i in range(1,m)]
            phys=[samples[i,'physical'][v][:,:,:3].astype('float32') @ LUMA*80 for i in range(m+1)]
            excess=lambda t: round(float(np.maximum(t-203,0).sum()),2)
            result['patches'].append(dict(center=[int(x),int(y)],pixels=len(pts),input_excess=[excess(t) for t in input_nits],
                generated_pq_excess=[excess(t) for t in output_nits],physical_excess=[excess(t) for t in phys]))
        return result
    verify(w>=480 and h>=96, 'chart dimensions')
    for k,nits in enumerate([101.5,203,406,609,812]):
        for alpha in (0,1):
            x,y = (w-480)//2 + k*96,(h-96)//2 + alpha*48
            roi = np.s_[y+12:y+36,x+16:x+80]
            inputs=[]
            mask = np.ones((24,64),bool)
            for i in (0,m):
                field = samples[i, 'linear_world'][roi].astype('float32')
                verify(np.max(np.abs(field[:,:,:3]*80-nits))<1 and np.all(field[:,:,3]==alpha), 'missing exact source chart')
                native = samples[i,'ngx_backbuffer'][roi]
                verify(np.all((native>>30)==3*alpha), 'wrong A2')
                pq = decode(native)
                verify(np.max(np.abs(pq-nits)) <= max(1,.006*nits), 'PQ chart light')
                inputs.append(pq @ LUMA)
                mask &= np.max(np.abs(samples[i,'physical'][roi][:,:,:3].astype('float32')*80 - nits),axis=-1)<1.5
            ref = .5*(inputs[0]+inputs[1])
            for i in range(1,m):
                decoded = decode(samples[i,'ngx_output'][roi])
                lum = decoded @ LUMA
                dp = samples[i,'physical'][roi][:,:,:3].astype('float32')*80
                radiometry = np.abs(lum - ref) <= max(2,.03*nits)
                ratio = np.quantile(lum/ref,[.05,.50,.95])
                decoded_physical = np.max(abs(decoded-dp),axis=-1)
                enough = np.count_nonzero(mask) >= .9*mask.size
                score = float(np.mean(radiometry[mask])) if mask.any() else 0
                closure = float(np.mean(decoded_physical[mask] <= 1.5)) if mask.any() else 0
                ok = enough and score >= .95 and closure >= .99
                result['passed'] &= ok
                result['patches'].append(dict(nits=nits,alpha=alpha,index=i,stable_clear_pixels=int(mask.sum()),
                    fraction_within_3pct=score,physical_decode_fraction_within_1_5nits=closure,
                    ratio_p05_med_p95=ratio.tolist(),output_a2_codes=np.unique(samples[i,'ngx_output'][roi]>>30).tolist(),passed=ok))
    return result


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('directory',type=Path)
    args = parser.parse_args()
    result = grade(args.directory)
    print(json.dumps(result, indent=2))
    raise SystemExit(0 if result['passed'] else 1)
