import struct
from sq import lzo1x

class Sq:
    def __init__(self, path, base, name=''):
        self.path=path; self.base=base; self.name=name
        self.f=open(path,'rb'); self.cache={}
        sb=self.raw(0,96)
        (magic,inodes,mkfs,bsize,frags,comp,blog,flags,noids,maj,minr)=struct.unpack('<IIIIIHHHHHH',sb[:32])
        assert magic==0x73717368, hex(magic)
        self.inodes=inodes; self.block_size=bsize; self.frags=frags
        self.comp=comp; self.block_log=blog; self.flags=flags
        (self.root,self.bytes_used,self.id_table,self.xattr_table,
         self.inode_start,self.dir_start,self.frag_start,self.lookup_start)=struct.unpack('<QQQQQQQQ',sb[32:96])
    def raw(self,off,n):
        self.f.seek(self.base+off); return self.f.read(n)
    def block(self, off_abs):
        if off_abs in self.cache: return self.cache[off_abs]
        ln=struct.unpack('<H',self.raw(off_abs,2))[0]
        size=ln&0x7fff
        data=self.raw(off_abs+2,size)
        out=data if (ln&0x8000) else lzo1x(data, 8192)
        self.cache[off_abs]=out
        return out
    def next_block(self, absb):
        ln=struct.unpack('<H',self.raw(absb,2))[0]
        return absb+2+(ln&0x7fff)
    def table_read(self, table_start, rel_block, offset, n):
        out=b''; absb=table_start+rel_block; off=offset
        while len(out)<n:
            b=self.block(absb)
            take=b[off:off+(n-len(out))]
            if not take and off>=len(b): break
            out+=take; off=0; absb=self.next_block(absb)
        return out[:n]
    def ibytes(self, ref, n):
        return self.table_read(self.inode_start, ref>>16, ref&0xffff, n)
    def inode_fields(self, ref):
        h=self.ibytes(ref,16)
        typ,mode,uid,gid,mt,ino=struct.unpack('<HHHHII',h)
        d={'type':typ,'mode':mode,'ino':ino,'mtime':mt}
        if typ in (1,8):
            body=self.ibytes(ref,16+(16 if typ==1 else 24))[16:]
            if typ==1:
                d['idx'],d['nlink'],d['size'],d['foff'],d['parent']=struct.unpack('<IIHHI',body[:16])
            else:
                d['nlink'],d['size'],d['idx'],d['parent'],d['ic'],d['foff'],d['xattr']=struct.unpack('<IIIIHHI',body[:24])
            d['kind']='dir'
        elif typ==2:
            body=self.ibytes(ref,32)[16:32]
            d['start'],d['frag'],d['foff'],d['size']=struct.unpack('<IIII',body)
            nblk=(d['size']+self.block_size-1)//self.block_size if d['frag']==0xffffffff else d['size']//self.block_size
            d['blocks']=list(struct.unpack('<%dI'%nblk, self.ibytes(ref,32+4*nblk)[32:])) if nblk else []
            d['kind']='file'
        elif typ==9:
            body=self.ibytes(ref,56)[16:56]
            d['start'],d['size'],d['sparse'],d['nlink'],d['frag'],d['foff'],d['xattr']=struct.unpack('<QQQIIII',body)
            nblk=(d['size']+self.block_size-1)//self.block_size if d['frag']==0xffffffff else d['size']//self.block_size
            d['blocks']=list(struct.unpack('<%dI'%nblk, self.ibytes(ref,56+4*nblk)[56:])) if nblk else []
            d['kind']='file'
        elif typ==3:
            body=self.ibytes(ref,24)[16:24]
            d['nlink'],ssize=struct.unpack('<II',body)
            d['size']=ssize
            d['target']=self.ibytes(ref,24+ssize)[24:]
            d['kind']='link'
        elif typ in (4,5,6,7):
            d['nlink']=struct.unpack('<I',self.ibytes(ref,20)[16:20])[0]; d['kind']='dev'
        else:
            d['nlink']=0; d['kind']='?'
        return d
    def listdir(self, ref):
        d=self.inode_fields(ref)
        raw=self.table_read(self.dir_start, d['idx'], d['foff'], d['size'])
        out=[]; p=0
        while p+12<=len(raw):
            count,sb,ino=struct.unpack('<III',raw[p:p+12]); p+=12
            for _ in range(count+1):
                if p+8>len(raw): return out
                o,delta,typ,sz=struct.unpack('<HhHH',raw[p:p+8]); p+=8
                name=raw[p:p+sz+1]; p+=sz+1
                out.append((name.decode('utf-8','replace'), typ, (sb<<16)|o, ino+delta))
        return out
    def walk(self, ref=None, prefix=''):
        res=[]
        if ref is None: ref=self.root
        for name,typ,cref,ino in self.listdir(ref):
            path=prefix+'/'+name
            res.append((path,typ,cref,ino))
            if typ in (1,8): res.extend(self.walk(cref,path))
        return res
    def fragment_block(self, idx):
        group=idx//512
        key=('fg',group)
        if key not in self.cache:
            ptr=struct.unpack('<Q',self.raw(self.frag_start+8*group,8))[0]
            self.cache[key]=self.block(ptr)
        e=self.cache[key][(idx%512)*16:(idx%512)*16+16]
        st=struct.unpack('<Q',e[:8])[0]
        k=('fb',st)
        if k not in self.cache:
            blob=self.raw(st, 1<<20)
            try:
                self.cache[k]=lzo1x(blob, self.block_size)
            except Exception:
                self.cache[k]=self.raw(st, self.block_size)
        return self.cache[k]
    def read_file(self, ref):
        d=self.inode_fields(ref)
        out=bytearray(); off=d['start']; size=d['size']; rem=size
        for ln in d['blocks']:
            blen=min(self.block_size, rem)
            sz=ln&0xffffff
            if sz==0:
                out += b'\x00'*blen
            else:
                data=self.raw(off,sz)
                dec=data if (ln&0x1000000) else lzo1x(data, self.block_size)
                out += dec
                off+=sz
            rem-=blen
        if d['frag']!=0xffffffff:
            fb=self.fragment_block(d['frag'])
            out += fb[d['foff']:d['foff']+(size-len(out))]
        return bytes(out[:size])
