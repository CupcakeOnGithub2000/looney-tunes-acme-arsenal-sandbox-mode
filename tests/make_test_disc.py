#!/usr/bin/env python3
"""Writes a synthetic Xbox 360 disc image for testing acme_install.

    make_test_disc.py <out.iso> <title-id-hex> <partition-offset-hex>

partition offset 0 = game-partition image (XISO); FD90000 = full XGD2 disc.
The image holds a fake default.xex (headers only, no code) with the given
title ID, a text file and a sub-folder. It contains no game data.
"""
import struct, sys
def xex(title):
    h = bytearray(0x400)
    h[0:4]=b'XEX2'
    struct.pack_into('>IIIII', h, 4, 0, 0x400, 0, 0x200, 2)
    struct.pack_into('>II', h, 0x18, 0x00040006, 0x100)
    struct.pack_into('>II', h, 0x20, 0x000003FF, 0x340)
    struct.pack_into('>IIII', h, 0x100, 0xAABBCCDD, 0x20000100, 0, title)
    h[0x112]=1; h[0x113]=1
    struct.pack_into('>II', h, 0x200, 0x184, 0x10000)   # security info: header size, image size
    struct.pack_into('>IHH', h, 0x340, 8, 0, 0)        # file format info: size, no encryption, no compression
    return bytes(h)
def build(path, title, partition):
    SEC=2048
    files = {'default.xex': xex(title), 'readme.txt': b'hello\n'}
    sub = {'level1.bin': bytes(range(256))*20}
    # layout sectors: 32 vd, 33 root table, 34 sub table, 35.. data
    data_sector = 35
    placed = {}
    blobs = []
    for name,content in list(files.items())+[('media/'+k,v) for k,v in sub.items()]:
        placed[name]=(data_sector,len(content)); blobs.append((data_sector,content))
        data_sector += (len(content)+SEC-1)//SEC
    def table(entries):  # list of (name, sector, size, isdir): chain via right pointers
        out=bytearray(); offs=[]
        for i,(n,sec,sz,d) in enumerate(entries):
            offs.append(len(out))
            rec = struct.pack('<HHIIBB', 0, 0, sec, sz, 0x10 if d else 0x20, len(n)) + n.encode()
            rec += b'\xff'*((-len(rec))%4)
            out += rec
        for i in range(len(entries)-1):
            struct.pack_into('<H', out, offs[i]+2, offs[i+1]//4)
        return bytes(out)
    subt = table([(k,)+placed['media/'+k]+(False,) for k in sub])
    root = table([(k,)+placed[k]+(False,) for k in files] + [('Media',34,len(subt),True)])
    img = bytearray(partition + data_sector*SEC)
    vd = b'MICROSOFT*XBOX*MEDIA' + struct.pack('<II', 33, len(root))
    img[partition+32*SEC:partition+32*SEC+len(vd)] = vd
    img[partition+33*SEC:partition+33*SEC+len(root)] = root
    img[partition+34*SEC:partition+34*SEC+len(subt)] = subt
    for sec,c in blobs: img[partition+sec*SEC:partition+sec*SEC+len(c)] = c
    open(path,'wb').write(img)
build(sys.argv[1], int(sys.argv[2],16), int(sys.argv[3],16))
