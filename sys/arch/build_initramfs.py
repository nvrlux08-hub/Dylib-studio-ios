#!/usr/bin/env python3
import os,gzip,stat,sys
root='initramfs-root'; out=[]
def add(path,arc):
    st=os.lstat(path); mode=st.st_mode
    data=open(path,'rb').read() if stat.S_ISREG(mode) else b''
    if stat.S_ISLNK(mode): data=os.readlink(path).encode()
    name=arc.encode()
    hdr=b'070701'+b''.join(b'%08x'%v for v in [len(out)+1,mode,0,0,1,0,len(data),0,0,0,0,len(name)+1,0])
    chunk=hdr+name+b'\0'; chunk+=b'\0'*((-len(chunk))%4)
    out.append(chunk); out.append(data+b'\0'*((-len(data))%4))
for r,dirs,files in os.walk(root):
    dirs.sort()
    for d in dirs: add(os.path.join(r,d),os.path.relpath(os.path.join(r,d),root))
    for f in sorted(files): add(os.path.join(r,f),os.path.relpath(os.path.join(r,f),root))
name=b'TRAILER!!!'
hdr=b'070701'+b''.join(b'%08x'%v for v in [0,0,0,0,1,0,0,0,0,0,0,len(name)+1,0])
chunk=hdr+name+b'\0'; chunk+=b'\0'*((-len(chunk))%4); out.append(chunk)
blob=b''.join(out)
open('artifacts/initramfs-arch.cpio','wb').write(blob)
gz=gzip.compress(blob,9)
open('artifacts/initramfs-arch.cpio.gz','wb').write(gz)
print(len(blob),len(gz),hex(0x49000000+len(gz)))
