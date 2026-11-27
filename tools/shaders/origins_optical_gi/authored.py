"""Recompile Pharos' five authored SM5 compute shaders with the Windows SDK D3DCompiler."""
import argparse
import hashlib
import os
from pathlib import Path
import subprocess
import tempfile
HERE=Path(__file__).resolve().parent
DEST=HERE.parents[2]/'src/rig/optical_gi'
KERNELS=('demand','gate','clear','prepare','verify')
def byte_array(data,name):
    # Preserve the initializer format of the five qualified kernels on a round trip.
    fmt = '#x' if name in ('demand','gate') else '#04x'
    return '\n'.join(','.join(format(v,fmt) for v in data[i:i+24])+',' for i in range(0,len(data),24))+'\n'
def wine_path(path):
    return 'Z:'+str(path.resolve()).replace('/','\\')
def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--compiler-dll',type=Path,required=True,help='absolute path to x86-64 d3dcompiler_47.dll')
    parser.add_argument('--wine-prefix',type=Path,help='existing disposable Wine prefix; defaults to a new temporary prefix')
    parser.add_argument('--cxx',default='x86_64-w64-mingw32-g++')
    parser.add_argument('--write',action='store_true',help='replace include files with the outputs; default is verification')
    args=parser.parse_args()
    library=args.compiler_dll.resolve()
    if not library.is_file():parser.error('compiler DLL is missing')
    with tempfile.TemporaryDirectory(prefix='pharos-gi-shaders-') as td:
        stage=Path(td)
        exe=stage/'compile.exe'
        subprocess.run([args.cxx,'-std=c++20','-static','-Os',str(HERE/'compile.cpp'),'-o',str(exe)],check=True)
        env=dict(os.environ,WINEPREFIX=str((args.wine_prefix or stage/'wine').resolve()),WINEDEBUG='-all',
                 WINEDLLOVERRIDES='d3dcompiler_47=n;winemenubuilder.exe=d')
        for name in KERNELS:
            target=stage/(name+'.dxbc')
            subprocess.run(['wine',str(exe),wine_path(library),wine_path(DEST/(name+'.hlsl')),wine_path(target)],env=env,check=True)
            data=target.read_bytes()
            if data[:4]!=b'DXBC' or int.from_bytes(data[24:28],'little')!=len(data):raise ValueError(f'invalid {name} DXBC')
            encoded=byte_array(data,name);include=DEST/(name+'.inc')
            if args.write:include.write_text(encoded)
            elif include.read_text()!=encoded:raise ValueError(f'{include.name} differs from compiler output')
            print(name,hashlib.sha256(data).hexdigest())
if __name__=='__main__':main()
