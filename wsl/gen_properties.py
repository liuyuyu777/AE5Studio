#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""生成 /dev/__properties__ 占位文件（20480 字节：16 字节头 + 全 0）。

固件里的属性系统由 shim 接管，这个文件只用于让刷入流程与早期版本保持逐字节一致
（头部 16 字节与历史文件相同，其余全 0）。
用法: python3 gen_properties.py [输出路径]
"""
import base64
import os
import sys

HEADER = base64.b64decode('FAAAAAAAAABQUk9Qq9Bu/A==')   # 14 00 00 00 00 00 00 00 'PROP' + 4 字节
SIZE = 20480


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else '/root/ae5/pack/bin/__properties__'
    d = os.path.dirname(out)
    if d:
        os.makedirs(d, exist_ok=True)
    with open(out, 'wb') as f:
        f.write(HEADER)
        f.write(b'\x00' * (SIZE - len(HEADER)))
    print('wrote %s (%d bytes)' % (out, SIZE))
    return 0


if __name__ == '__main__':
    sys.exit(main())