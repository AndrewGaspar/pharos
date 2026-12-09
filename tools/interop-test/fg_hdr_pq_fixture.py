#!/usr/bin/env python3
"""CPU-only file oracle. Exercises packed RGB10A2, closure, ordering and counterexamples."""
import hashlib
import json
import tempfile
from pathlib import Path
import numpy as np
from fg_hdr_pq_grade import encode, decode, grade


def write_json(path, obj):
    path.write_text(json.dumps(obj))


def fixture(root, multiplier=2, scale=1.0, corrupt_output=False):
    w,h = 480,96
    img = np.zeros((h,w,4),'<f2')
    for k, n in enumerate([101.5,203,406,609,812]):
        img[:,96*k:96*(k+1),:3] = n/80
    img[48:,:,3] = 1
    def pack(scale):
        c = encode(img[:,:,:3].astype('float32')*80*scale).astype('uint32')
        return c[:,:,0]|(c[:,:,1]<<10)|(c[:,:,2]<<20)|(img[:,:,3].astype('uint32')*3<<30)
    source = pack(1.)
    out = pack(scale)
    gimg=img.copy()
    gimg[:,:,:3]=decode(out)/80
    frames=[]; rows=[]
    for i in range(multiplier+1):
        generated = 0 < i < multiplier
        serial=2801+(i>0)
        index=i if generated else 0
        def save(a,name):
            a.tofile(root/name)
            return hashlib.sha256((root/name).read_bytes()).hexdigest()
        fhash=save(gimg if generated else img,f'{i}.raw')
        write_json(root/f'{i}.json',dict(width=w,height=h,dxgi_format=10,dxgi_color_space=1,row_bytes=8*w))
        frames.append(dict(serial=serial,index=index,kind='G' if generated else 'R',present_seq=10+i,
            carrier_frame=120+(i>0),result='S_OK',swapchain_epoch=3,hud_path='spatial_native',
            multiplier=multiplier,capture=f'{i}.json',sha256=fhash))
        for role,data in ([('ngx_output',out)] if generated else [('linear_world',img),('ngx_backbuffer',source),('ngx_hudless',source)]):
            name=f'{i}-{role}.raw'
            rows.append(dict(role=role,leg=i,serial=serial,index=index+(corrupt_output and generated),
                present_seq=10+i,dxgi_format=(10 if role=='linear_world' else 24),file=name,sha256=save(data,name)))
    write_json(root/'manifest.json',dict(serial=2802,swapchain_epoch=3,multiplier=multiplier,frames=frames))
    write_json(root/'boundary.json',dict(version=1,epoch=3,width=w,height=h,chart=True,ngx_color_buffers_hdr=1,surfaces=rows))


if __name__=='__main__':
    with tempfile.TemporaryDirectory() as d:
        p=Path(d)
        for m in (2,6):
            fixture(p,m)
            r=grade(p)
            assert r['passed'] and len(r['patches'])==10*(m-1) and r['encoder_max_code_errors']==[0,0]
        fixture(p,scale=.91)
        r=grade(p)
        assert not r['passed'] and all(not s['passed'] for s in r['patches'])
        fixture(p,corrupt_output=True)
        try: grade(p)
        except ValueError as exc: assert str(exc)=='boundary stamp'
        else: raise AssertionError('accepted stale boundary')
    print('2x and 6x identity pass; 9% dimming and displaced output stamp rejected')
