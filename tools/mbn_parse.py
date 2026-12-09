#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Qualcomm MBN/ELF 结构解析 + 哈希自洽性验证
用法: mbn_parse.py <file.mbn> [--verify] [--dump-sig]
输出: ELF 头 / phdr 列表 / hash 段(raw) / MBN header(image_id,sig_ptr,sig_size,cert_chain)
"""
import sys, struct, hashlib, json

def u32(b, o): return struct.unpack_from('<I', b, o)[0]

def parse_elf(data, path):
    info = {}
    if data[:4] != b'\x7fELF':
        return None
    e_ident = data[:16]
    ei_class = e_ident[4]          # 1=32bit 2=64bit
    ei_data  = e_ident[5]          # 1=LE
    e_machine, = struct.unpack_from('<H', data, 18)
    e_type, = struct.unpack_from('<H', data, 16)
    e_entry, = struct.unpack_from('<I', data, 24)
    e_phoff, = struct.unpack_from('<I', data, 28)
    e_phentsize, = struct.unpack_from('<H', data, 42)
    e_phnum, = struct.unpack_from('<H', data, 44)
    info.update(dict(kind='ELF', width=32 if ei_class == 1 else 64,
                     machine=hex(e_machine), etype=e_type,
                     entry=hex(e_entry), phoff=e_phoff,
                     phentsize=e_phentsize, phnum=e_phnum))
    phdrs = []
    for i in range(e_phnum):
        o = e_phoff + i * e_phentsize
        p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags, p_align = \
            struct.unpack_from('<8I', data, o)
        phdrs.append(dict(idx=i, type=p_type, off=p_offset, vaddr=p_vaddr,
                          paddr=p_paddr, filesz=p_filesz, memsz=p_memsz,
                          flags=p_flags, align=p_align))
    info['phdrs'] = phdrs
    return info

def parse_hash_segment(data, seg_off, seg_size):
    """Qualcomm hash segment:
        uint32 num_entries
        uint8  hash[num_entries][32]   (SHA-256)
        ... 之后可能跟 signature_blob / MBN header
    """
    out = {'seg_off': seg_off, 'seg_size': seg_size}
    n = u32(data, seg_off)
    out['num_entries'] = n
    if n > 64:
        out['error'] = 'num_entries insane (%d) -> 不是标准 hash 段' % n
        return out
    hashes = []
    for i in range(n):
        h = data[seg_off + 4 + i * 32: seg_off + 4 + (i + 1) * 32]
        hashes.append(h.hex())
    out['hashes'] = hashes
    # 签名块 / MBN header：从 hash 段尾部往前找 image_id 等字段
    tail_start = seg_off + 4 + n * 32
    out['tail_off'] = tail_start
    out['tail_raw_prefix'] = data[tail_start:tail_start + 64].hex()
    return out

def find_mbn_header(data, seg_off, seg_size):
    """在 hash 段尾部找 MBN header:
       uint32 image_id, header_vsn, image_src, image_dest_ptr,
              image_size, code_size, sig_ptr, sig_size,
              cert_chain_ptr, cert_chain_size  (32/64bit 混排)
       用签名块特征识别：sig_size 与 cert_chain_size 非 0 且在文件范围内
    """
    cands = []
    for o in range(seg_off, seg_off + seg_size - 40, 4):
        try:
            f = struct.unpack_from('<10I', data, o)
        except struct.error:
            continue
        image_id, hdr_vsn, image_src, dest, isize, csize, sig_ptr, sig_size, cc_ptr, cc_size = f
        if hdr_vsn not in (0, 3, 6):
            continue
        if not (0 < isize <= len(data)):
            continue
        if not (0 <= sig_size < len(data)):
            continue
        if sig_size == 0 and cc_size == 0:
            continue
        if cc_size and not (0 < cc_size < len(data)):
            continue
        cands.append(dict(off=o, image_id=image_id, header_vsn=hdr_vsn,
                          image_src=hex(image_src), dest=hex(dest),
                          image_size=isize, code_size=csize,
                          sig_ptr=hex(sig_ptr), sig_size=sig_size,
                          cert_chain_ptr=hex(cc_ptr), cert_chain_size=cc_size))
    return cands

def verify_hashes(data, info, hs, limit=None):
    """qualcomm: hash 表第 i 项 = SHA256(segment i 的 p_filesz 字节)，跳过 hash 段自身"""
    ph = [p for p in info['phdrs']]
    # 排除 hash 段（第二个 p_type==0 的 phdr，或 filesz>0x400 的那个）
    real = []
    for p in ph:
        if p['filesz'] == 0:
            continue
        real.append(p)
    # 第 0 个通常是文件头镜像区(p_type 0, off 0)，hash 覆盖它的情况也存在
    results = []
    hashes = hs['hashes']
    # 常见布局：hash[0] 对应 phdr[1]（hash 段自身? 不含）—— 这里做穷举匹配
    covered = {}
    for h_i, hv in enumerate(hashes):
        hv_b = bytes.fromhex(hv)
        # 尝试匹配任何一个 segment
        for p in real:
            seg = data[p['off']:p['off'] + p['filesz']]
            if hashlib.sha256(seg).digest() == hv_b:
                covered[h_i] = dict(phdr=p['idx'], off=p['off'], filesz=p['filesz'],
                                    vaddr=hex(p['vaddr']), match=True)
                break
        else:
            covered[h_i] = dict(match=False)
    # 有多少个 LOAD 段没被任何 hash 覆盖
    matched_phdrs = set(c['phdr'] for c in covered.values() if c.get('match'))
    uncovered = [dict(idx=p['idx'], off=p['off'], filesz=p['filesz'],
                      vaddr=hex(p['vaddr']), flags=p['flags'])
                 for p in real if p['idx'] not in matched_phdrs]
    return dict(per_hash=covered, uncovered_phdrs=uncovered,
                n_hashes=len(hashes), n_matched=sum(1 for c in covered.values() if c.get('match')))

def main():
    path = sys.argv[1]
    data = open(path, 'rb').read()
    print('== file: %s  size=%d  sha256=%s' % (path, len(data), hashlib.sha256(data).hexdigest()))
    info = parse_elf(data, path)
    if info is None:
        print('== 非 ELF（Samsung MBN header 格式）。前 0x50 字节:')
        print('   ' + data[:0x50].hex())
        f = struct.unpack_from('<8I', data, 0)
        print('   前 8 个 u32: ' + ', '.join('0x%08x' % x for x in f))
        print('   magic=0x%08x  word1=0x%08x  word2=%u(=0x%x)  word5=0x%x' %
              (f[0], f[1], f[2], f[2], f[5]))
        return
    print('== ELF: machine=%s entry=%s phnum=%d' % (info['machine'], info['entry'], info['phnum']))
    for p in info['phdrs']:
        tag = 'NULL/hash?' if p['type'] == 0 else ('LOAD' if p['type'] == 1 else 'T%d' % p['type'])
        print('  [%2d] %-9s off=0x%08x vaddr=0x%08x filesz=0x%08x memsz=0x%08x flags=%d' %
              (p['idx'], tag, p['off'], p['vaddr'], p['filesz'], p['memsz'], p['flags']))
    # hash 段 = 第二个 type==0 且 filesz 大的 phdr
    cands = [p for p in info['phdrs'] if p['type'] == 0 and p['filesz'] > 0x400]
    if not cands:
        print('== 找不到 hash 段 (无 p_type=0 且 size>0x400 的 phdr)')
        return
    hs = cands[0]
    print('== hash segment @ off=0x%x size=0x%x' % (hs['off'], hs['filesz']))
    parsed = parse_hash_segment(data, hs['off'], hs['filesz'])
    print('   num_entries=%s  tail_off=0x%x' % (parsed.get('num_entries'), parsed.get('tail_off', 0)))
    print('   tail_raw_prefix=%s' % parsed.get('tail_raw_prefix'))
    hdrs = find_mbn_header(data, hs['off'], hs['filesz'])
    for c in hdrs[:4]:
        print('   MBN hdr cand @0x%x: %s' % (c['off'], json.dumps(c)))
    if '--verify' in sys.argv:
        v = verify_hashes(data, info, parsed)
        print('== hash 自洽性: %d/%d 匹配' % (v['n_matched'], v['n_hashes']))
        for i, c in v['per_hash'].items():
            print('   hash[%02d]: %s' % (i, json.dumps(c)))
        print('== 未被 hash 覆盖的 segment:')
        for p in v['uncovered_phdrs']:
            print('   ' + json.dumps(p))

if __name__ == '__main__':
    main()
