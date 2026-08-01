#!/usr/bin/env python3
"""session 表耗尽后的状态确认 + 抢救：
brute-force 一段 transfer_id 区间发 FILE_PUT_END，命中悬挂 session 即释放。"""
import struct
import sys

import protocol as P
from fuzz_epass import ORACLE_TIMEOUT_MS
from stress_epass import SDev, pattern_bytes

dev = SDev()
print("alive:", dev.alive())


def rr(typ, payload, rid, tmo=ORACLE_TIMEOUT_MS):
    dev.send_frame(typ, payload, rid=rid)
    return dev.recv_frame(tmo)


def try_begin(path):
    fr = rr(P.MSG_FILE_PUT_BEGIN, P.encode_kv([("path", path)]), 0x9000)
    if fr.type == P.MSG_STATUS:
        rr(P.MSG_FILE_PUT_END, struct.pack("<I", 0x9000), 0x9000)
        return True
    print("BEGIN 被拒:", P.decode_kv(fr.payload).get("message"))
    return False


print("当前能否上传:", try_begin("/tmp/probe.bin"))

freed = 0
for tid in range(0x1000, 0x1400):
    fr = rr(P.MSG_FILE_PUT_END, struct.pack("<I", tid), tid)
    if fr.type == P.MSG_STATUS:
        freed += 1
print(f"brute-force END 释放了 {freed} 个悬挂 session")

ok = try_begin("/tmp/probe2.bin")
print("释放后能否上传:", ok)
sys.exit(0 if ok else 1)
