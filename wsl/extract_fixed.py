#!/usr/bin/env python3
"""从 GEMINI 固件包解出三个 squashfs 分区（修正版）。

与 pc/extract_all.py 的区别：
  rootfs 里 /application、/media、/mnt、/system、/var、/home 都是
  "-> /tmp/sp/xxx/" 的绝对符号链接（真机 init.rc 在运行时才建 /tmp/sp/*）。
  原脚本按 rootfs->spsdk->spapp 顺序解，spapp 会顺着 /application 这个
  悬空链接写到宿主的 /tmp/sp/application（不存在）→ 全部 ENOENT。

本脚本：
  1. 先解 rootfs；
  2. 预先建好 <DEST>/tmp/sp/{application,home,media,mnt,system,var}；
  3. spapp 解到 <DEST>/tmp/sp/application（等价于 guest 里的 /application）；
  4. spsdk 解到 <DEST>/usr/local。
写入前对 base 做"在 DEST 内部跟随符号链接"的解析，保证不会写到宿主路径。

用法： python3 extract_fixed.py <PACK.BIN> <DEST>
"""
import os, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', 'src'))
sys.path.insert(0, HERE)
import sq2

PARTS = [
    ('rootfs', 0x774800, '.'),
    ('spapp', 0x3399800, 'tmp/sp/application'),
    ('spsdk', 0xB8A800, 'usr/local'),
]

SP_DIRS = ['application', 'home', 'media', 'mnt', 'system', 'var']


def resolve_in(root, rel):
    """在 root 内部逐段解析 symlink，返回真实路径（不越出 root）。"""
    cur = os.path.abspath(root)
    for part in [p for p in rel.split('/') if p and p != '.']:
        nxt = os.path.join(cur, part)
        if os.path.islink(nxt):
            tgt = os.readlink(nxt)
            if tgt.startswith('/'):
                nxt = os.path.join(os.path.abspath(root), tgt.lstrip('/'))
            else:
                nxt = os.path.normpath(os.path.join(cur, tgt))
        cur = os.path.normpath(nxt)
    return cur


def extract(pack, dest, name, off, sub):
    base = resolve_in(dest, sub) if sub != '.' else os.path.abspath(dest)
    os.makedirs(base, exist_ok=True)
    print('== %-7s @ +0x%06x -> %s  (base=%s)' % (name, off, sub, base), flush=True)
    s = sq2.Sq(pack, 0x400 + off, name)
    total = {'file': 0, 'link': 0, 'dir': 0, 'dev': 0, 'other': 0}
    for path, typ, ref, ino in s.walk():
        d = s.inode_fields(ref)
        out = os.path.join(base, path.lstrip('/'))
        kind = d['kind']
        try:
            if kind == 'dir':
                os.makedirs(out, exist_ok=True)
                total['dir'] += 1
            elif kind == 'file':
                os.makedirs(os.path.dirname(out), exist_ok=True)
                if os.path.islink(out):
                    os.remove(out)
                with open(out, 'wb') as f:
                    f.write(s.read_file(ref))
                total['file'] += 1
            elif kind == 'link':
                os.makedirs(os.path.dirname(out), exist_ok=True)
                if os.path.lexists(out):
                    os.remove(out)
                os.symlink(d['target'].decode('utf-8', 'replace'), out)
                total['link'] += 1
            elif kind == 'dev':
                os.makedirs(os.path.dirname(out), exist_ok=True)
                if not os.path.lexists(out):
                    open(out, 'wb').close()
                total['dev'] += 1
            else:
                total['other'] += 1
                continue
        except Exception as e:
            print('  !! %s: %s' % (path, e), flush=True)
            continue
        if kind != 'link':
            try:
                os.chmod(out, d['mode'] & 0o7777)
            except Exception:
                pass
    print('   %s' % total, flush=True)


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    pack, dest = sys.argv[1], sys.argv[2]
    os.makedirs(dest, exist_ok=True)
    for name, off, sub in PARTS:
        if name == 'rootfs':
            extract(pack, dest, name, off, sub)
            for d in SP_DIRS:
                os.makedirs(os.path.join(dest, 'tmp', 'sp', d), exist_ok=True)
        else:
            extract(pack, dest, name, off, sub)
    print('done')
    return 0


if __name__ == '__main__':
    sys.exit(main())
