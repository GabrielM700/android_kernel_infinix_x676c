#!/usr/bin/env python3
"""One more page of shared metadata per buffer: MOVZ w10, #0x1950 -> #0x2950 where the
allocator adds the size of the gralloc metadata to the client's reserved region."""
import sys,struct
d=bytearray(open(sys.argv[1],'rb').read())
old=struct.pack('<I',0x52832a0a); new=struct.pack('<I',0x52852a0a)
# movz w10,#0x1950 | adrp x0 | add x0,x0 | add x1,x9,x10 | stp x1,x9,[x8,#0xf0]
pat=[i for i in range(0,len(d)-20,4) if d[i:i+4]==old and struct.unpack_from('<I',d,i+12)[0]==0x8b0a0121 and struct.unpack_from('<I',d,i+16)[0]==0xa90f2501]
if len(pat)!=1: sys.exit('allocator desconhecido: %d trechos iguais; nada foi mudado'%len(pat))
d[pat[0]:pat[0]+4]=new; open(sys.argv[2],'wb').write(d); print('trecho em 0x%x trocado'%pat[0])
