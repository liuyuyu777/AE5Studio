#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""固件包通用补丁器（install / restore 之后自动执行）。

设计原则：
  1) 只按 **特征字节** 定位，不依赖固定地址 —— 换包、换版本只要逻辑还在就能命中；
  2) 幂等 —— 重复执行不会重复改，也不会误改已打过的库；
  3) 首次改动前自动备份 <file>.orig，便于回滚；
  4) 永远返回 0，补丁失败不能挡住刷包流程，只在日志里留下说明。

用法：
    python3 ae5_postpatch.py [rootfs]      # 默认 /root/ae5/root
"""
import os
import sys

ROOT = sys.argv[1] if len(sys.argv) > 1 else '/root/ae5/root'

# 每条规则：在名为 file 的库里找 find 字节串，替换成 repl（等长）
RULES = [
    dict(
        name='ride-gear-number',
        file='libdashclustoractivity.so',
        find='14bf02230323',   # ite + movne r3,#2 + moveq r3,#3（骑行分支的挡位枚举）
        repl='14bf02230123',   # 非驻车 → INFOobj_show(1)，走 default 分支不写字母
        desc='骑行卡默认显示速度数字，不再常驻大写 R 挡字母',
    ),
]

# 供人看的说明：为什么这样改
NOTES = {
    'ride-gear-number':
        'slot_delayUpdateGear 里"非驻车"原本投递 gear=3(R)，INFOobj_show 的 3 号分支会写死 "R" 字母；'
        '改成 1 号分支（只 setVisible/setPos/setFont，不写文本），冷启动即为纯数字速度卡。',
}


def patch_file(path, rule):
    """返回 ('applied'|'already'|'no-pattern'|'error', 说明)"""
    try:
        with open(path, 'rb') as f:
            data = bytearray(f.read())
    except OSError as e:
        return 'error', str(e)

    find = bytes.fromhex(rule['find'])
    repl = bytes.fromhex(rule['repl'])
    if len(find) != len(repl):
        return 'error', 'find/repl 长度不一致'

    hits = []
    i = 0
    while True:
        j = data.find(find, i)
        if j < 0:
            break
        hits.append(j)
        i = j + 1

    if not hits:
        if data.find(repl) >= 0:
            return 'already', '已是打过补丁的库'
        return 'no-pattern', '未找到特征码（该包可能逻辑不同，已跳过）'

    bak = path + '.orig'
    if not os.path.exists(bak):
        try:
            with open(bak, 'wb') as f:
                f.write(data)
        except OSError as e:
            return 'error', '备份失败: %s' % e

    for h in hits:
        data[h:h + len(repl)] = repl
    try:
        with open(path, 'wb') as f:
            f.write(data)
    except OSError as e:
        return 'error', '写回失败: %s' % e
    return 'applied', '命中 %d 处: %s' % (len(hits), ', '.join(hex(h) for h in hits))


def main():
    targets = {}
    for rule in RULES:
        targets.setdefault(rule['file'], []).append(rule)

    found_any = False
    for dirpath, _dirnames, filenames in os.walk(ROOT):
        for fn in filenames:
            rules = targets.get(fn)
            if not rules:
                continue
            path = os.path.join(dirpath, fn)
            for rule in rules:
                found_any = True
                state, info = patch_file(path, rule)
                print('[patch] %-22s %-10s %s | %s' % (rule['name'], state, path, info))
                if state == 'applied':
                    print('[patch] 说明: %s' % NOTES.get(rule['name'], ''))

    if not found_any:
        print('[patch] 包里没有需要打补丁的库，跳过')
    return 0


if __name__ == '__main__':
    sys.exit(main())
