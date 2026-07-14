#!/usr/bin/env python3
"""
epass 模式 raw-USB fuzzer + 存活 oracle。

直接操作 bulk 端点（绕过高层 client.py），精确控制字节边界、ZLP、注入畸形帧，
每个用例后发合法 HELLO 判活；卡死则记录原始字节并用 SET_INTERFACE 恢复。

用法:
    .venv/bin/python fuzz_epass.py [--rounds N] [--report PATH] [--only cat]
类别 cat: h1_malformed h2_out_zlp h3_in_boundary h4_resync random
"""
from __future__ import annotations

import argparse
import os
import struct
import sys
import time
import random
import traceback
from typing import Optional, List, Tuple

import usb.core
import usb.util

import protocol as P

VID, PID = 0x1D6B, 0x0203
IFACE = 0
SCRATCH = "/tmp/epass_fuzz"
ORACLE_TIMEOUT_MS = 3000
DRAIN_TIMEOUT_MS = 300


def hexpreview(b: bytes, limit: int = 64) -> str:
    h = b[:limit].hex()
    return h + ("..." if len(b) > limit else "")


class Dev:
    def __init__(self) -> None:
        self.dev = None
        self.ep_in = None
        self.ep_out = None
        self.mps = 64
        self.rxbuf = bytearray()
        self.open()

    def open(self) -> None:
        self.dev = usb.core.find(idVendor=VID, idProduct=PID)
        if self.dev is None:
            raise RuntimeError("设备未找到 (Chrome 是否还占着?)")
        try:
            if self.dev.is_kernel_driver_active(IFACE):
                self.dev.detach_kernel_driver(IFACE)
        except (NotImplementedError, ValueError, usb.core.USBError):
            pass
        self.dev.set_configuration()
        cfg = self.dev.get_active_configuration()
        intf = usb.util.find_descriptor(cfg, bInterfaceNumber=IFACE)
        self.ep_in = usb.util.find_descriptor(
            intf, custom_match=lambda e: usb.util.endpoint_direction(e.bEndpointAddress) == usb.util.ENDPOINT_IN)
        self.ep_out = usb.util.find_descriptor(
            intf, custom_match=lambda e: usb.util.endpoint_direction(e.bEndpointAddress) == usb.util.ENDPOINT_OUT)
        if not self.ep_in or not self.ep_out:
            raise RuntimeError("未找到 bulk IN/OUT 端点")
        self.mps = self.ep_in.wMaxPacketSize
        self.rxbuf = bytearray()

    # ---- 低层 IO ----
    def raw_out(self, data: bytes) -> None:
        self.ep_out.write(data, timeout=ORACLE_TIMEOUT_MS)

    def zlp_out(self) -> None:
        self.ep_out.write(b"", timeout=ORACLE_TIMEOUT_MS)

    def _read_some(self, size: int, timeout_ms: int) -> None:
        chunk = self.ep_in.read(max(size, self.mps), timeout=timeout_ms)
        while chunk is not None and len(chunk) == 0:
            chunk = self.ep_in.read(max(size, self.mps), timeout=timeout_ms)
        self.rxbuf.extend(bytes(chunk))

    def recv_frame(self, timeout_ms: int) -> P.Frame:
        while len(self.rxbuf) < P.HEADER_SIZE:
            self._read_some(P.HEADER_SIZE - len(self.rxbuf), timeout_ms)
        magic, ver, typ, fl, rid, plen, crc = struct.unpack("<IHHIIII", bytes(self.rxbuf[:P.HEADER_SIZE]))
        if plen > 8 * 1024 * 1024:
            raise ValueError("payload too large in reply")
        need = P.HEADER_SIZE + plen
        while len(self.rxbuf) < need:
            self._read_some(need - len(self.rxbuf), timeout_ms)
        raw = bytes(self.rxbuf[:need])
        del self.rxbuf[:need]
        return P.decode_frame(raw)

    # ---- 发一个合法帧（按 mps 规则补 OUT ZLP）----
    def send_frame(self, typ: int, payload: bytes = b"", rid: int = 1, zlp: Optional[bool] = None) -> None:
        raw = P.Frame(type=typ, request_id=rid, payload=payload).encode()
        self.raw_out(raw)
        do_zlp = (len(raw) % self.mps == 0) if zlp is None else zlp
        if do_zlp:
            try:
                self.zlp_out()
            except usb.core.USBError:
                pass

    def drain(self) -> None:
        """尽力清空 IN 侧残留响应，不阻塞。"""
        self.rxbuf = bytearray()
        for _ in range(64):
            try:
                c = self.ep_in.read(self.mps, timeout=DRAIN_TIMEOUT_MS)
            except usb.core.USBError:
                break
            if c is None or len(c) == 0:
                break

    # ---- oracle: 设备是否还活着 ----
    def alive(self) -> bool:
        try:
            self.drain()
            self.send_frame(P.MSG_HELLO, b"", rid=0xA11EBABE & 0xFFFFFFFF)
            fr = self.recv_frame(ORACLE_TIMEOUT_MS)
            return fr.type == P.MSG_STATUS
        except Exception:
            return False

    def recover(self) -> bool:
        """优先 SET_INTERFACE（记忆: 可恢复），失败再 USB reset。"""
        for attempt in ("altset", "altset", "reset"):
            try:
                if attempt == "altset":
                    self.dev.set_interface_altsetting(interface=IFACE, alternate_setting=0)
                else:
                    self.dev.reset()
                    time.sleep(1.0)
                    self.open()
                time.sleep(0.3)
                self.rxbuf = bytearray()
                if self.alive():
                    return True
            except Exception:
                try:
                    self.open()
                except Exception:
                    pass
                time.sleep(0.3)
        return False


# ============ 用例结果记录 ============
class Report:
    def __init__(self, path: str) -> None:
        self.path = path
        self.rows: List[Tuple[str, str, str, str]] = []  # cat, name, verdict, detail
        self.wedges = 0
        self.total = 0

    def add(self, cat: str, name: str, verdict: str, detail: str = "") -> None:
        self.total += 1
        if verdict == "WEDGE":
            self.wedges += 1
        self.rows.append((cat, name, verdict, detail))
        mark = {"OK": "  ok", "WEDGE": "!!WEDGE", "RECOVERED": "  recovered", "MISMATCH": " MISMATCH", "ERR": " err"}.get(verdict, verdict)
        print(f"[{cat}] {name:<42} {mark} {detail}")

    def write(self) -> None:
        lines = ["# epass fuzz 报告", "",
                 f"生成: {time.strftime('%Y-%m-%d %H:%M:%S')}",
                 f"用例总数: {self.total}  卡死(WEDGE): {self.wedges}", ""]
        by_cat = {}
        for cat, name, verdict, detail in self.rows:
            by_cat.setdefault(cat, []).append((name, verdict, detail))
        for cat, items in by_cat.items():
            lines.append(f"## {cat}")
            lines.append("")
            for name, verdict, detail in items:
                lines.append(f"- **{verdict}** `{name}` {detail}")
            lines.append("")
        os.makedirs(os.path.dirname(self.path), exist_ok=True)
        with open(self.path, "w") as f:
            f.write("\n".join(lines))
        print(f"\n报告写入 {self.path}")


# ============ 用例封装 ============
def guarded(dev: Dev, rep: Report, cat: str, name: str, action, detail_ok: str = "") -> None:
    """
    运行一个"注入 action 后必须仍存活"的用例。
    action() 抛异常记 ERR；之后 alive() 失败记 WEDGE 并尝试恢复。
    """
    # 预检：确保起点是活的
    if not dev.alive():
        if not dev.recover():
            rep.add(cat, name, "ERR", "起点已卡死且无法恢复，跳过")
            return
    try:
        action()
    except usb.core.USBError as e:
        # 写失败本身可能就是设备侧拒收/断连的信号
        detail = f"注入时 USBError: {e}"
    except Exception as e:
        rep.add(cat, name, "ERR", f"用例内部异常: {e}")
        return
    else:
        detail = detail_ok
    if dev.alive():
        rep.add(cat, name, "OK", detail)
    else:
        raw = detail_ok
        recovered = dev.recover()
        rep.add(cat, name, "WEDGE", (detail + " | " if detail else "") +
                ("SET_INTERFACE 恢复成功" if recovered else "恢复失败!!"))


# ---- H1: 畸形帧 ----
def bad_frame(magic=P.MAGIC, ver=P.VERSION, typ=P.MSG_HELLO, flags=0, rid=1, plen=0, crc=0, payload=b"") -> bytes:
    return struct.pack("<IHHIIII", magic, ver, typ, flags, rid, plen, crc) + payload


def cat_h1(dev: Dev, rep: Report) -> None:
    cat = "h1_malformed"
    # 坏 magic
    guarded(dev, rep, cat, "bad_magic",
            lambda: dev.raw_out(bad_frame(magic=0xDEADBEEF)),
            "24B 头，magic=0xDEADBEEF")
    # 错 version
    guarded(dev, rep, cat, "bad_version",
            lambda: dev.raw_out(bad_frame(ver=0x9999)),
            "version=0x9999")
    # CRC 错（magic/len 都合法，payload 与 CRC 不符）
    pl = b"hello-payload"
    guarded(dev, rep, cat, "bad_crc",
            lambda: dev.raw_out(bad_frame(typ=P.MSG_HELLO, plen=len(pl), crc=0xFFFFFFFF, payload=pl)),
            "合法头+payload，CRC 故意错")
    # 未知 type，但结构合法（CRC 正确）
    def unknown_type():
        raw = P.Frame(type=0x7777, request_id=1, payload=b"x").encode()
        dev.raw_out(raw)
        if len(raw) % dev.mps == 0:
            dev.zlp_out()
    guarded(dev, rep, cat, "unknown_type", unknown_type, "type=0x7777 CRC 正确")
    # payload_len 超限 (>8MB)，不发 payload 本体
    guarded(dev, rep, cat, "oversized_plen",
            lambda: dev.raw_out(bad_frame(plen=0xFFFFFFFF)),
            "plen=0xFFFFFFFF 只发头")
    # 合法头但 payload_len 与实际不符（声明 4 只发头）→ 触发 frame-stale
    # 单独放 h4，这里只测能立即判定的畸形


# ---- H2: OUT 方向 ZLP ----
def padded_stat_payload(target_total: int) -> bytes:
    """构造一个 FILE_STAT 的 KV payload，使 24+len(payload) == target_total。"""
    # KV: count(2) + [klen(2)+vlen(2)+'path'+value]
    # 固定 key='path'(4B)，value 用可变长填充路径(scratch 下一个不存在的名字)
    base_overhead = 2 + 2 + 2 + len("path")  # =10
    need_payload = target_total - P.HEADER_SIZE
    val_len = need_payload - base_overhead
    prefix = SCRATCH + "/z"
    if val_len < len(prefix):
        val_len = len(prefix)
    value = (prefix + "a" * max(0, val_len - len(prefix)))[:val_len]
    return P.encode_kv([("path", value)])


def cat_h2(dev: Dev, rep: Report) -> None:
    cat = "h2_out_zlp"
    mps = dev.mps
    # (a) 总长为 mps 整数倍 + 正确补 ZLP —— 这是 client.py 的正常做法，
    #     若设备把 ZLP 的 0 长度 read 当 EOF，这里就会 WEDGE
    total = mps * 4  # 256
    pl = padded_stat_payload(total)
    assert P.HEADER_SIZE + len(pl) == total, (P.HEADER_SIZE + len(pl), total)
    def stat_with_zlp():
        dev.send_frame(P.MSG_FILE_STAT, pl, rid=1, zlp=True)
        # 设备会回一个 ERROR(stat failed) 或 STATUS；收掉它
        dev.recv_frame(ORACLE_TIMEOUT_MS)
    guarded(dev, rep, cat, f"total={total}_with_zlp", stat_with_zlp, "64 整数倍帧+正确 ZLP")

    # (b) 总长为 mps 整数倍但故意不补 ZLP —— 设备 read 收不到短包，
    #     应靠 frame-stale/正常解析处理；测其是否 WEDGE
    total2 = mps * 3  # 192
    pl2 = padded_stat_payload(total2)
    def stat_no_zlp():
        dev.send_frame(P.MSG_FILE_STAT, pl2, rid=2, zlp=False)
        try:
            dev.recv_frame(ORACLE_TIMEOUT_MS)
        except Exception:
            pass
    guarded(dev, rep, cat, f"total={total2}_no_zlp", stat_no_zlp, "64 整数倍帧但缺 ZLP")

    # (c) 非 mps 整数倍帧却多补一个 ZLP —— 多余 ZLP 应被吞掉
    total3 = mps * 2 + 5  # 133
    pl3 = padded_stat_payload(total3)
    def stat_extra_zlp():
        dev.send_frame(P.MSG_FILE_STAT, pl3, rid=3, zlp=False)
        dev.zlp_out()  # 多余
        try:
            dev.recv_frame(ORACLE_TIMEOUT_MS)
        except Exception:
            pass
    guarded(dev, rep, cat, f"total={total3}_extra_zlp", stat_extra_zlp, "非整数倍帧+多余 ZLP")


# ---- H3: IN 方向边界 (ranged FILE_GET) ----
def do_put(dev: Dev, path: str, data: bytes) -> None:
    rid = 0x100
    dev.send_frame(P.MSG_FILE_PUT_BEGIN, P.encode_kv([("path", path)]), rid=rid)
    dev.recv_frame(ORACLE_TIMEOUT_MS)
    off = 0
    CH = 4096
    while off < len(data):
        piece = data[off:off + CH]
        dev.send_frame(P.MSG_FILE_PUT_CHUNK, struct.pack("<I", rid) + piece, rid=rid)
        dev.recv_frame(ORACLE_TIMEOUT_MS)
        off += len(piece)
    dev.send_frame(P.MSG_FILE_PUT_END, struct.pack("<I", rid), rid=rid)
    dev.recv_frame(ORACLE_TIMEOUT_MS)


def cat_h3(dev: Dev, rep: Report) -> None:
    cat = "h3_in_boundary"
    # mkdir scratch
    dev.send_frame(P.MSG_FILE_MKDIR, P.encode_kv([("path", SCRATCH), ("parents", "1")]), rid=0x50)
    try:
        dev.recv_frame(ORACLE_TIMEOUT_MS)
    except Exception:
        pass
    remote = SCRATCH + "/blob.bin"
    N = 40000
    data = bytes((i * 31 + 7) & 0xFF for i in range(N))
    do_put(dev, remote, data)
    if not dev.alive():
        dev.recover()

    # 扫边界 length：总回帧 = 24 + length，覆盖 64 边界与 16KB 分块边界
    lengths = [0, 1, 40, 63, 64, 65, 127, 128, 129, 191, 192, 193, 511, 512, 513,
               16360, 16384, 16408, 16416, 32768, 39999, 40000]
    for L in lengths:
        rid = 0x200 + (L & 0xFFF)
        want = min(L, N)
        expect = data[:want]

        def get_ranged(L=L, rid=rid, expect=expect):
            dev.send_frame(P.MSG_FILE_GET,
                           P.encode_kv([("path", remote), ("offset", "0"), ("length", str(L))]),
                           rid=rid)
            fr = dev.recv_frame(ORACLE_TIMEOUT_MS + 2000)
            if fr.type != P.MSG_FILE_GET:
                raise ValueError(f"回帧 type={fr.type} 非 FILE_GET")
            if bytes(fr.payload) != expect:
                raise ValueError(f"payload 不符: got {len(fr.payload)}B want {len(expect)}B")

        # 用 guarded 但这里"正确性"也要判：包一层
        try:
            if not dev.alive():
                dev.recover()
            get_ranged()
        except Exception as e:
            if dev.alive():
                rep.add(cat, f"get_len={L}", "MISMATCH", str(e))
            else:
                ok = dev.recover()
                rep.add(cat, f"get_len={L}", "WEDGE",
                        str(e) + (" | 恢复成功" if ok else " | 恢复失败"))
            continue
        rep.add(cat, f"get_len={L}", "OK", f"回帧 {24 + want}B CRC 校验通过")


# ---- H4: 失步/重连自愈 ----
def cat_h4(dev: Dev, rep: Report) -> None:
    cat = "h4_resync"

    # (a) 半截头(声明合法但只发 12/24 字节) 后立刻补齐剩余 → 应正常完成
    def split_header():
        raw = P.Frame(type=P.MSG_HELLO, request_id=7).encode()
        dev.raw_out(raw[:12])
        time.sleep(0.2)
        dev.raw_out(raw[12:])
        if len(raw) % dev.mps == 0:
            dev.zlp_out()
        dev.recv_frame(ORACLE_TIMEOUT_MS)
    guarded(dev, rep, cat, "split_header_then_complete", split_header, "24B 头拆成 12+12")

    # (b) 坏帧后紧跟合法帧：若 H1 成立，设备已断，合法帧收不到 → WEDGE
    def garbage_then_valid():
        dev.raw_out(b"\x00\x11\x22\x33" * 8)  # 32B 垃圾(坏 magic)
        raw = P.Frame(type=P.MSG_HELLO, request_id=8).encode()
        dev.raw_out(raw)
        if len(raw) % dev.mps == 0:
            dev.zlp_out()
        dev.recv_frame(ORACLE_TIMEOUT_MS)
    guarded(dev, rep, cat, "garbage_then_valid_frame", garbage_then_valid, "32B 垃圾 + 合法 HELLO")

    # (c) 一帧拆成 1 字节一写
    def byte_by_byte():
        raw = P.Frame(type=P.MSG_HELLO, request_id=9).encode()
        for b in raw:
            dev.raw_out(bytes([b]))
        if len(raw) % dev.mps == 0:
            dev.zlp_out()
        dev.recv_frame(ORACLE_TIMEOUT_MS)
    guarded(dev, rep, cat, "byte_by_byte", byte_by_byte, "逐字节写一整帧")

    # (d) mid-frame abort + 重连(dispose/reopen，模拟 Chrome 刷新不 reset)
    def abort_reconnect():
        raw = P.Frame(type=P.MSG_HELLO, request_id=10, payload=b"x" * 40).encode()
        dev.raw_out(raw[:20])  # 半帧
        usb.util.dispose_resources(dev.dev)
        time.sleep(0.5)
        dev.open()
        dev.send_frame(P.MSG_HELLO, b"", rid=11)
        dev.recv_frame(ORACLE_TIMEOUT_MS)
    guarded(dev, rep, cat, "abort_then_reconnect", abort_reconnect, "半帧后重开设备再发合法帧")


# ---- 随机灌 ----
SAFE_TYPES = [P.MSG_HELLO, P.MSG_DEVINFO, P.MSG_FILE_LIST, P.MSG_FILE_STAT]


def cat_random(dev: Dev, rep: Report, rounds: int) -> None:
    cat = "random"
    wedged = 0
    for i in range(rounds):
        r = random.random()
        try:
            if not dev.alive():
                dev.recover()
            if r < 0.5:
                # 合法帧(随机类型/随机 payload 长度)
                typ = random.choice(SAFE_TYPES)
                if typ in (P.MSG_FILE_LIST, P.MSG_FILE_STAT):
                    pl = P.encode_kv([("path", SCRATCH)])
                else:
                    pl = b"\x00" * random.choice([0, 1, 40, 63, 200])
                dev.send_frame(typ, pl, rid=random.randint(1, 1 << 20))
                try:
                    dev.recv_frame(ORACLE_TIMEOUT_MS)
                except Exception:
                    pass
            elif r < 0.8:
                # 随机长度垃圾(可能碰巧 64 整数倍)
                n = random.randint(1, 300)
                dev.raw_out(os.urandom(n))
                if n % dev.mps == 0:
                    dev.zlp_out()
            else:
                # 畸形头(随机字段)
                dev.raw_out(bad_frame(magic=random.randint(0, (1 << 32) - 1),
                                      plen=random.randint(0, 1 << 20),
                                      typ=random.randint(0, 0xFFFF)))
        except usb.core.USBError:
            pass
        if not dev.alive():
            wedged += 1
            ok = dev.recover()
            rep.add(cat, f"round{i}", "WEDGE", "已恢复" if ok else "恢复失败")
    rep.add(cat, f"summary_{rounds}rounds", "OK" if wedged == 0 else "WEDGE",
            f"{rounds} 轮随机, 卡死 {wedged} 次")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--rounds", type=int, default=200)
    ap.add_argument("--report", default=os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                                      "..", "fuzz_report.md"))
    ap.add_argument("--only", default=None,
                    help="逗号分隔类别: h1_malformed h2_out_zlp h3_in_boundary h4_resync random")
    args = ap.parse_args()

    dev = Dev()
    print(f"设备已连接, mps={dev.mps}, ep_in=0x{dev.ep_in.bEndpointAddress:02x} "
          f"ep_out=0x{dev.ep_out.bEndpointAddress:02x}")
    if not dev.alive():
        print("!! 起始 oracle 失败, 尝试恢复")
        if not dev.recover():
            print("!! 无法与设备正常握手, 退出")
            return 1

    rep = Report(os.path.abspath(args.report))
    only = set(args.only.split(",")) if args.only else None

    def run(name, fn):
        if only and name not in only:
            return
        print(f"\n===== {name} =====")
        fn()

    try:
        run("h1_malformed", lambda: cat_h1(dev, rep))
        run("h2_out_zlp", lambda: cat_h2(dev, rep))
        run("h3_in_boundary", lambda: cat_h3(dev, rep))
        run("h4_resync", lambda: cat_h4(dev, rep))
        run("random", lambda: cat_random(dev, rep, args.rounds))
    finally:
        rep.write()
        print(f"\n总计 {rep.total} 用例, 卡死 {rep.wedges}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
