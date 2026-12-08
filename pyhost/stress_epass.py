#!/usr/bin/env python3
"""
epass 模式边界/压力测试：峰值带宽、大文件、极限帧、会话耗尽、ENOSPC、内存泄漏。

与 fuzz_epass.py 互补：fuzz 打畸形帧，这里全部用合法协议流量，专测
"合法但极端"的负载下设备会不会卡死(WEDGE)、数据会不会错(MISMATCH)。
每个用例后用 HELLO 判活，卡死记录后 SET_INTERFACE 恢复。

用法:
    .venv/bin/python stress_epass.py [--only cat,cat] [--extreme] [--report PATH]
类别: quick bandwidth bigfile frames sessions enospc soak
--extreme 追加 8MB 单帧 PUT_CHUNK（可能触发设备 OOM，默认不跑）
"""
from __future__ import annotations

import argparse
import hashlib
import os
import struct
import sys
import time
from typing import Dict, List, Optional, Tuple

import usb.core

import protocol as P
from fuzz_epass import Dev, Report, ORACLE_TIMEOUT_MS

IO_TIMEOUT_MS = 120_000   # NAND 脏页回写会阻塞设备侧 read/write，放宽
SCRATCH_TMP = "/tmp/epass_stress"       # tmpfs，只放小文件
MAX_PAYLOAD = 8 * 1024 * 1024
DEFAULT_CHUNK = 16 * 1024 - 4


def md5(data: bytes) -> str:
    return hashlib.md5(data).hexdigest()


def pattern_bytes(n: int, seed: int = 0) -> bytes:
    # 可复现非重复模式，压缩不友好，避免总线/文件系统侧的巧合性通过
    out = bytearray(n)
    x = (seed * 2654435761 + 1) & 0xFFFFFFFF
    for i in range(n):
        x = (x * 1103515245 + 12345) & 0xFFFFFFFF
        out[i] = (x >> 16) & 0xFF
    return bytes(out)


def pattern_big(n: int, seed: int = 0) -> bytes:
    # 逐字节 LCG 生成大缓冲太慢；用 64KB 母块+块号扰动拼出 n 字节
    block = pattern_bytes(64 * 1024, seed)
    out = bytearray()
    i = 0
    while len(out) < n:
        out.extend(bytes(((b + i) & 0xFF) for b in block[:1024]) + block[1024:])
        i += 1
    return bytes(out[:n])


class SDev(Dev):
    """加长超时版 Dev：大文件写慢速存储时单帧应答可能等几十秒。"""

    def raw_out(self, data: bytes) -> None:
        self.ep_out.write(data, timeout=IO_TIMEOUT_MS)

    def zlp_out(self) -> None:
        self.ep_out.write(b"", timeout=IO_TIMEOUT_MS)


class Ctx:
    def __init__(self, dev: SDev, rep: Report) -> None:
        self.dev = dev
        self.rep = rep
        self.rid = 0x1000
        self.max_rtt = 0.0   # 单帧最大往返时间，观察"接近卡死"的尾延迟

    def next_rid(self) -> int:
        self.rid += 1
        return self.rid

    # ---- 计时的请求-应答原语 ----
    def rr(self, typ: int, payload: bytes, rid: int, timeout_ms: int = IO_TIMEOUT_MS) -> P.Frame:
        t0 = time.monotonic()
        self.dev.send_frame(typ, payload, rid=rid)
        fr = self.dev.recv_frame(timeout_ms)
        rtt = time.monotonic() - t0
        self.max_rtt = max(self.max_rtt, rtt)
        return fr

    def rr_status(self, typ: int, payload: bytes, rid: int, timeout_ms: int = IO_TIMEOUT_MS) -> Dict[str, str]:
        fr = self.rr(typ, payload, rid, timeout_ms)
        if fr.type == P.MSG_ERROR:
            kv = P.decode_kv(fr.payload)
            raise RuntimeError("ERROR: " + kv.get("message", "?"))
        if fr.type != P.MSG_STATUS:
            raise RuntimeError(f"意外类型 {fr.type}")
        return P.decode_kv(fr.payload)

    # ---- 高层操作 ----
    def put(self, remote: str, data: bytes, chunk: int = DEFAULT_CHUNK,
            desire_storage: Optional[str] = None) -> float:
        """返回耗时(s)。任一帧 ERROR 即抛异常（session 已销毁，不续发）。"""
        rid = self.next_rid()
        items = [("path", remote)]
        if desire_storage:
            items.append(("desire_storage", desire_storage))
        t0 = time.monotonic()
        self.rr_status(P.MSG_FILE_PUT_BEGIN, P.encode_kv(items), rid)
        off = 0
        while off < len(data):
            piece = data[off:off + chunk]
            self.rr_status(P.MSG_FILE_PUT_CHUNK, struct.pack("<I", rid) + piece, rid)
            off += len(piece)
        self.rr_status(P.MSG_FILE_PUT_END, struct.pack("<I", rid), rid)
        return time.monotonic() - t0

    def get_ranged(self, remote: str, offset: int, length: int,
                   timeout_ms: int = IO_TIMEOUT_MS) -> bytes:
        rid = self.next_rid()
        fr = self.rr(P.MSG_FILE_GET,
                     P.encode_kv([("path", remote), ("offset", str(offset)),
                                  ("length", str(length))]), rid, timeout_ms)
        if fr.type == P.MSG_ERROR:
            raise RuntimeError("ERROR: " + P.decode_kv(fr.payload).get("message", "?"))
        if fr.type != P.MSG_FILE_GET:
            raise RuntimeError(f"意外类型 {fr.type}")
        return bytes(fr.payload)

    def get_whole(self, remote: str, timeout_ms: int = IO_TIMEOUT_MS) -> bytes:
        rid = self.next_rid()
        fr = self.rr(P.MSG_FILE_GET, P.encode_kv([("path", remote)]), rid, timeout_ms)
        if fr.type == P.MSG_ERROR:
            raise RuntimeError("ERROR: " + P.decode_kv(fr.payload).get("message", "?"))
        return bytes(fr.payload)

    def rm(self, remote: str) -> None:
        try:
            self.rr_status(P.MSG_FILE_DELETE, P.encode_kv([("path", remote)]),
                           self.next_rid())
        except Exception:
            pass

    def exec(self, cmd: str, timeout_ms: int = 15000) -> P.CommandResult:
        rid = self.next_rid()
        fr = self.rr(P.MSG_COMMAND_EXEC,
                     P.encode_command_exec(cmd, timeout_ms=timeout_ms),
                     rid, timeout_ms + 5000)
        if fr.type != P.MSG_COMMAND_RESULT:
            raise RuntimeError(f"exec 回帧类型 {fr.type}")
        return P.decode_command_result(fr.payload)

    def devinfo(self) -> Dict[str, str]:
        fr = self.rr(P.MSG_DEVINFO, b"", self.next_rid())
        return P.decode_kv(fr.payload)


def run_case(ctx: Ctx, cat: str, name: str, action, detail_fmt=None) -> None:
    """action() 正常返回记 OK(detail 可由返回值格式化)；抛异常记 MISMATCH/ERR；
    之后判活，死了记 WEDGE 并恢复。"""
    dev, rep = ctx.dev, ctx.rep
    if not dev.alive():
        if not dev.recover():
            rep.add(cat, name, "ERR", "起点卡死且无法恢复，跳过")
            return
    verdict, detail = "OK", ""
    try:
        r = action()
        if detail_fmt:
            detail = detail_fmt(r)
    except usb.core.USBError as e:
        verdict, detail = "ERR", f"USB 超时/错误: {e}"
    except Exception as e:
        verdict, detail = "MISMATCH", str(e)
    if not dev.alive():
        ok = dev.recover()
        rep.add(cat, name, "WEDGE",
                (detail + " | " if detail else "") +
                ("SET_INTERFACE 恢复成功" if ok else "恢复失败!!"))
        return
    rep.add(cat, name, verdict, detail)


def mbps(nbytes: int, secs: float) -> str:
    return f"{nbytes / secs / 1024 / 1024:.2f} MB/s" if secs > 0 else "?"


# ================= 用例类别 =================

def pick_storage(info: Dict[str, str]) -> Tuple[str, str, int]:
    """返回 (根目录, desire_storage, 可用字节)。优先 SD（容量大、写坏不心疼）。"""
    if info.get("sd_mounted") == "1":
        free = int(info.get("sd_free_bytes", "0"))
        if free > 16 * 1024 * 1024:
            return "/sd/epass_stress", "sd", free
    free = int(info.get("nand_free_bytes", "0"))
    return "/root/.epass/epass_stress", "nand", free


def cat_quick(ctx: Ctx, root: str, storage: str) -> None:
    cat = "quick"

    def zero_byte():
        remote = root + "/zero.bin"
        ctx.put(remote, b"", desire_storage=storage)
        st = ctx.rr_status(P.MSG_FILE_STAT, P.encode_kv([("path", remote)]), ctx.next_rid())
        if st.get("size") != "0":
            raise ValueError(f"stat size={st.get('size')} 应为 0")
        got = ctx.get_whole(remote)
        if got != b"":
            raise ValueError(f"get 返回 {len(got)}B 应为 0")
        ctx.rm(remote)
    run_case(ctx, cat, "zero_byte_file", zero_byte, lambda _: "0 字节文件 put/stat/get 一致")

    def rapid_small():
        n = 300
        t0 = time.monotonic()
        worst = 0.0
        for i in range(n):
            t1 = time.monotonic()
            fr = ctx.rr(P.MSG_HELLO, b"", ctx.next_rid(), ORACLE_TIMEOUT_MS)
            if fr.type != P.MSG_STATUS:
                raise ValueError(f"第 {i} 次 HELLO 回 {fr.type}")
            worst = max(worst, time.monotonic() - t1)
        el = time.monotonic() - t0
        return n / el, worst
    run_case(ctx, cat, "rapid_hello_300", rapid_small,
             lambda r: f"{r[0]:.0f} ops/s, 最差单次 {r[1]*1000:.0f}ms")


def cat_bandwidth(ctx: Ctx, root: str, storage: str) -> None:
    cat = "bandwidth"
    size = 4 * 1024 * 1024
    data = pattern_big(size, seed=1)
    remote = root + "/bw.bin"

    def up():
        el = ctx.put(remote, data, desire_storage=storage)
        return el
    run_case(ctx, cat, f"put_{size//1024//1024}MB_chunk16K", up,
             lambda el: f"{mbps(size, el)}, 单帧最大往返 {ctx.max_rtt:.1f}s")

    def down_ranged():
        ctx.max_rtt = 0.0
        t0 = time.monotonic()
        got = bytearray()
        seg = 2 * 1024 * 1024
        while len(got) < size:
            got.extend(ctx.get_ranged(remote, len(got), seg))
        el = time.monotonic() - t0
        if md5(got) != md5(data):
            raise ValueError("下行数据 md5 不符")
        return el
    run_case(ctx, cat, "get_ranged_2MB_seg", down_ranged,
             lambda el: f"{mbps(size, el)}, md5 一致, 最大往返 {ctx.max_rtt:.1f}s")

    def down_whole():
        t0 = time.monotonic()
        got = ctx.get_whole(remote)   # ≤8MB 单帧路径
        el = time.monotonic() - t0
        if md5(got) != md5(data):
            raise ValueError("单帧下行 md5 不符")
        return el
    run_case(ctx, cat, "get_singleframe_4MB", down_whole,
             lambda el: f"{mbps(size, el)}, md5 一致")
    ctx.rm(remote)


def cat_bigfile(ctx: Ctx, root: str, storage: str, free: int) -> None:
    cat = "bigfile"
    # 留 8MB 余量；全速 USB ~1MB/s，封顶 24MB 控制时长
    size = min(free - 8 * 1024 * 1024, 24 * 1024 * 1024)
    if size < 10 * 1024 * 1024:
        ctx.rep.add(cat, "large_file", "ERR", f"可用空间不足({free}B)，跳过")
        return
    data = pattern_big(size, seed=2)
    remote = root + "/big.bin"
    local_md5 = md5(data)

    def big():
        el = ctx.put(remote, data, desire_storage=storage)
        r = ctx.exec(f"md5sum {remote}", timeout_ms=60_000)
        dev_md5 = r.stdout.split()[0].decode() if r.stdout else "?"
        if dev_md5 != local_md5:
            raise ValueError(f"设备侧 md5 {dev_md5} != 本地 {local_md5}")
        return size, el
    run_case(ctx, cat, f"put_{size//1024//1024}MB_verify_md5", big,
             lambda r: f"{mbps(r[0], r[1])}, 设备侧 md5 一致")

    def big_down():
        t0 = time.monotonic()
        got = bytearray()
        seg = 4 * 1024 * 1024
        while len(got) < size:
            piece = ctx.get_ranged(remote, len(got), seg)
            if not piece:
                break
            got.extend(piece)
        el = time.monotonic() - t0
        if len(got) != size or md5(got) != local_md5:
            raise ValueError(f"回读 {len(got)}B/md5 不符")
        return el
    run_case(ctx, cat, "get_back_4MB_seg", big_down,
             lambda el: f"{mbps(size, el)}, md5 一致")
    ctx.rm(remote)


def cat_frames(ctx: Ctx, root: str, storage: str, extreme: bool) -> None:
    """帧尺寸边界：chunk 扫描 + 巨型单帧。"""
    cat = "frames"

    # PUT_CHUNK 帧总长 = 24(头)+4(tid)+chunk；chunk≡36 (mod 64) 时命中 ZLP 边界
    sweeps = [1, 36, 63, 64, 65, 100, 4096, 16356, 16380, 16384]
    for ch in sweeps:
        n = ch * 3 + 7
        data = pattern_bytes(n, seed=ch)
        remote = f"{SCRATCH_TMP}/c{ch}.bin"

        def one(ch=ch, n=n, data=data, remote=remote):
            ctx.put(remote, data, chunk=ch)
            got = ctx.get_whole(remote)
            if got != data:
                raise ValueError(f"回读 {len(got)}B 与写入 {n}B 不符")
            ctx.rm(remote)
        run_case(ctx, cat, f"put_chunk={ch}", one,
                 lambda _: f"帧总长 {28 + ch}B" + (" (64 整数倍)" if (28 + ch) % 64 == 0 else ""))

    # GET 请求 length=8MB 整（等于 MAX_PAYLOAD 的回帧 payload 上限）
    def get_8mb_cap():
        remote = SCRATCH_TMP + "/cap.bin"
        data = pattern_bytes(1024, seed=99)
        ctx.put(remote, data)
        got = ctx.get_ranged(remote, 0, MAX_PAYLOAD)   # 超过文件长，应回整个文件
        if got != data:
            raise ValueError("length>文件长的 ranged GET 结果不符")
        ctx.rm(remote)
    run_case(ctx, cat, "get_length=8MB_on_1KB_file", get_8mb_cap,
             lambda _: "length 超文件长被截断为实际大小")

    # 单帧 1MB PUT_CHUNK：设备须整帧 malloc；RAM 预算敏感
    def big_chunk(sz: int):
        data = pattern_big(sz, seed=3)
        remote = root + "/bigchunk.bin"
        ctx.put(remote, data, chunk=sz, desire_storage=storage)
        got = ctx.get_ranged(remote, 0, sz)
        if md5(got) != md5(data):
            raise ValueError("大 chunk 回读 md5 不符")
        ctx.rm(remote)
    run_case(ctx, cat, "put_single_chunk_1MB", lambda: big_chunk(1024 * 1024),
             lambda _: "1MB 单帧整收整存, 回读一致")
    if extreme:
        # 8MB-4 数据 + 4B tid = 恰好 MAX_PAYLOAD；设备侧一次 malloc 8MB
        run_case(ctx, cat, "put_single_chunk_8MB_extreme",
                 lambda: big_chunk(MAX_PAYLOAD - 4),
                 lambda _: "8MB 极限单帧, 回读一致")


def cat_sessions(ctx: Ctx, root: str, storage: str) -> None:
    """上传 session 表耗尽（上限 16）：第 17 个 BEGIN 应优雅报错而非卡死。"""
    cat = "sessions"

    def exhaust():
        errs = 0
        opened = 0
        for i in range(20):
            rid = ctx.next_rid()
            items = [("path", f"{SCRATCH_TMP}/sess{i}.bin")]
            try:
                ctx.rr_status(P.MSG_FILE_PUT_BEGIN, P.encode_kv(items), rid)
                opened += 1
            except RuntimeError:
                errs += 1
        if errs == 0:
            raise ValueError(f"20 个悬挂 BEGIN 全部成功，session 上限未生效?")
        return opened, errs
    run_case(ctx, cat, "dangling_begin_x20", exhaust,
             lambda r: f"成功 {r[0]} 个后开始拒绝({r[1]} 个 ERROR)，未卡死")

    # 恢复（SET_INTERFACE 应清掉悬挂 session），之后正常上传必须成功
    ctx.dev.recover()

    def after():
        remote = SCRATCH_TMP + "/after_sess.bin"
        data = pattern_bytes(5000, seed=7)
        ctx.put(remote, data)
        got = ctx.get_whole(remote)
        if got != data:
            raise ValueError("恢复后上传数据不符")
        ctx.rm(remote)
    run_case(ctx, cat, "recover_then_put", after, lambda _: "恢复后 session 表可用")


def cat_enospc(ctx: Ctx, info: Dict[str, str]) -> None:
    """写满 NAND 边界：应在 5MB 预留处优雅 ERROR，session 销毁，设备存活。"""
    cat = "enospc"
    free = int(info.get("nand_free_bytes", "0"))
    if free <= 0 or free > 48 * 1024 * 1024:
        ctx.rep.add(cat, "fill_nand", "ERR", f"nand_free={free}B 不适合此测试，跳过")
        return
    target = free + 2 * 1024 * 1024   # 必然装不下
    remote = "/root/.epass/epass_stress/fill.bin"

    def fill():
        data_block = pattern_big(DEFAULT_CHUNK * 64, seed=5)  # ~1MB 循环用
        rid = ctx.next_rid()
        ctx.rr_status(P.MSG_FILE_PUT_BEGIN,
                      P.encode_kv([("path", remote), ("desire_storage", "nand")]), rid)
        sent = 0
        try:
            while sent < target:
                piece = data_block[sent % len(data_block):][:DEFAULT_CHUNK]
                ctx.rr_status(P.MSG_FILE_PUT_CHUNK, struct.pack("<I", rid) + piece, rid)
                sent += len(piece)
        except RuntimeError as e:
            return sent, str(e)   # 期望路径：中途 ERROR
        # 全部写完了？预留机制没拦住
        ctx.rr_status(P.MSG_FILE_PUT_END, struct.pack("<I", rid), rid)
        raise ValueError(f"写入 {sent}B 超过 free={free}B 却未报错，5MB 预留未生效?")
    run_case(ctx, cat, "fill_nand_until_error", fill,
             lambda r: f"写到 {r[0]//1024//1024}MB/{free//1024//1024}MB 时优雅报错: {r[1][:60]}")
    ctx.rm(remote)
    # 确认预留后仍有余量
    def check_free():
        info2 = ctx.devinfo()
        f2 = int(info2.get("nand_free_bytes", "0"))
        if f2 < 4 * 1024 * 1024:
            raise ValueError(f"清理后 nand_free={f2}B，预留空间被吃掉了")
        return f2
    run_case(ctx, cat, "free_space_after_cleanup", check_free,
             lambda f2: f"清理后 nand_free={f2//1024//1024}MB")


def cat_soak(ctx: Ctx, root: str, storage: str) -> None:
    """循环 put/get/rm 观察设备侧内存增长（RssAnon 预算 <512KB）。"""
    cat = "soak"

    def rss() -> int:
        r = ctx.exec(
            "for p in /proc/[0-9]*; do "
            "grep -q usb_aio_handler $p/comm 2>/dev/null && grep RssAnon $p/status; done")
        try:
            return int(r.stdout.split()[1])
        except Exception:
            raise ValueError(f"读不到 RssAnon: {r.stdout!r} {r.stderr!r}")

    def soak():
        before = rss()
        data = pattern_bytes(128 * 1024, seed=6)
        remote = SCRATCH_TMP + "/soak.bin"
        for i in range(25):
            ctx.put(remote, data)
            got = ctx.get_whole(remote)
            if md5(got) != md5(data):
                raise ValueError(f"第 {i} 轮回读不符")
            ctx.rm(remote)
        after = rss()
        return before, after
    run_case(ctx, cat, "putgetrm_x25_rss", soak,
             lambda r: f"RssAnon {r[0]}KB -> {r[1]}KB (Δ{r[1]-r[0]:+d}KB)")


# ================= main =================

def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--only", default=None,
                    help="逗号分隔: quick bandwidth bigfile frames sessions enospc soak")
    ap.add_argument("--extreme", action="store_true", help="追加 8MB 单帧用例(可能 OOM)")
    ap.add_argument("--report", default=os.path.join(
        os.path.dirname(os.path.abspath(__file__)), "..", "stress_report.md"))
    args = ap.parse_args()
    only = set(args.only.split(",")) if args.only else None

    dev = SDev()
    print(f"设备已连接, mps={dev.mps}")
    if not dev.alive() and not dev.recover():
        print("!! 无法与设备握手", file=sys.stderr)
        return 1

    rep = Report(os.path.abspath(args.report))
    ctx = Ctx(dev, rep)

    info = ctx.devinfo()
    root, storage, free = pick_storage(info)
    print(f"存储: {storage} root={root} free={free//1024//1024}MB "
          f"(nand_free={int(info.get('nand_free_bytes','0'))//1024//1024}MB "
          f"sd_mounted={info.get('sd_mounted')})")
    for base in (SCRATCH_TMP, root):
        try:
            ctx.rr_status(P.MSG_FILE_MKDIR,
                          P.encode_kv([("path", base), ("parents", "1")]), ctx.next_rid())
        except Exception:
            pass

    def run(name, fn):
        if only and name not in only:
            return
        print(f"\n===== {name} =====")
        ctx.max_rtt = 0.0
        fn()

    try:
        run("quick", lambda: cat_quick(ctx, root, storage))
        run("bandwidth", lambda: cat_bandwidth(ctx, root, storage))
        run("bigfile", lambda: cat_bigfile(ctx, root, storage, free))
        run("frames", lambda: cat_frames(ctx, root, storage, args.extreme))
        run("soak", lambda: cat_soak(ctx, root, storage))
        run("sessions", lambda: cat_sessions(ctx, root, storage))
        run("enospc", lambda: cat_enospc(ctx, info))
    finally:
        # 清理设备上的残留
        for p in (SCRATCH_TMP, root + ""):
            try:
                ctx.rr_status(P.MSG_FILE_DELETE, P.encode_kv([("path", p)]), ctx.next_rid())
            except Exception:
                pass
        rep.write()
        print(f"\n总计 {rep.total} 用例, 卡死 {rep.wedges}")
    return 0 if rep.wedges == 0 else 2


if __name__ == "__main__":
    sys.exit(main())
