#!/usr/bin/env python3
# collect.py BUILD OUT -- puts QuinVM for Windows together in OUT: the programs, and just those libraries they need.
import os, re, shutil, subprocess, sys
build, out = sys.argv[1:3]
win = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '.deps', 'win')
root, tool = win + '/root/clang64', win + '/compiler/bin/x86_64-w64-mingw32-'
if os.environ.get('QUINVM_CLANG64'):                      # on Windows itself: MSYS2's folder, C:/msys64/clang64
    root = os.environ['QUINVM_CLANG64']
    tool = root + '/bin/llvm-'
os.makedirs(out + '/platforms', exist_ok=True)
todo = []
for f in ['quinvm.exe', 'quinvm.com'] + sys.argv[3:]:
    subprocess.run([tool + 'strip', '-o', f'{out}/{f}', f'{build}/{f}'], check=True)
    todo.append(f'{build}/{f}')
shutil.copy(root + '/share/qt6/plugins/platforms/qwindows.dll', out + '/platforms/')
todo.append(out + '/platforms/qwindows.dll')
have = {f.lower(): f for f in os.listdir(root + '/bin') if f.lower().endswith('.dll')}
done = set()
while todo:
    names = subprocess.run([tool + 'objdump', '-p', todo.pop()], capture_output=True, text=True, check=True).stdout
    for n in re.findall(r'DLL Name: (\S+)', names):
        if n.lower() in done or n.lower() not in have: continue        # the others come with Windows
        done.add(n.lower())
        shutil.copy(f'{root}/bin/{have[n.lower()]}', out)
        todo.append(f'{root}/bin/{have[n.lower()]}')
# What the libraries' licences ask to be passed on.
if os.path.isdir(out + '/licenses'): shutil.rmtree(out + '/licenses')
shutil.copytree(root + '/share/licenses', out + '/licenses', symlinks=False)
print(len(done), 'libraries,', sum(os.path.getsize(os.path.join(d, f)) for d, _, fs in os.walk(out) for f in fs) >> 20, 'MB')
