"""Run the production Python uploader against the C responder over pipes."""
import hashlib
import os
from pathlib import Path
import select
import shlex
import struct
import subprocess
import sys
import tempfile
import time
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "pyhost"))
import client
import protocol as p


class PipeClient(client.UsbResponderClient):
    wMaxPacketSize = 512

    def __init__(self, server):
        self.server = server
        self._req = 0
        self._timeout = 5000
        self._rxbuf = bytearray()
        self._ep_in = self._ep_out = self
        self._device_sends_zlp = False
        self.sent = []
        self.drop = set()
        self.chunks = 0
        self.late = False

    def read(self, size, timeout):
        if not select.select([self.server.stdout], [], [], 5)[0]:
            raise TimeoutError("no response from test server")
        data = os.read(self.server.stdout.fileno(), size)
        if not data:
            raise EOFError("server exited")
        return data

    def write(self, data, timeout):
        return os.write(self.server.stdin.fileno(), data)

    def _send_frame(self, typ, payload=b"", req_id=None):
        self.sent.append(typ)
        return super()._send_frame(typ, payload, req_id)

    def _recv_frame(self, timeout_ms=None):
        if self.sent[-1] in (p.MSG_PUT_CHUNK_V2, p.MSG_FILE_PUT_CHUNK):
            self.chunks += 1
            if self.chunks in self.drop:
                if not self.late:
                    super()._recv_frame(timeout_ms)
                raise client.usb.core.USBTimeoutError("lost ACK")
        return super()._recv_frame(timeout_ms)

    def request(self, typ, payload, rid=None):
        return self._expect_kv(self._send_frame(typ, payload, rid))


class UploadTest(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.dest = self.root / "target"
        self.dest.write_bytes(b"OLD")
        self.args = p.encode_kv([("path", str(self.dest)), ("perm", "0600")])
        events, self.ep0 = os.pipe()
        self.addCleanup(os.close, self.ep0)
        try:
            cmd = shlex.split(os.environ["USB_TEST_SERVER"]) + [str(events)]
            self.server = subprocess.Popen(cmd, pass_fds=(events,),
                                           stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        finally:
            os.close(events)
        self.c = PipeClient(self.server)
        self.addCleanup(self.finish)

    def finish(self):
        self.server.stdin.close()
        try:
            self.assertEqual(self.server.wait(5), 0)
        finally:
            self.server.stdout.close()
            if self.server.poll() is None:
                self.server.kill()
                self.server.wait()
        self.assertFalse(list(self.root.glob(".epass-usb-*")))

    def begin(self, rid=1111, args=None):
        value = self.c.request(40, args or self.args, rid)
        return struct.pack("<IQ", rid, int(value["token"], 16))

    def chunk(self, key, offset, data):
        self.c.request(41, key + struct.pack("<Q", offset) + data)

    def end(self, key, data, length=None):
        length = len(data) if length is None else length
        self.c.request(42, key + struct.pack("<Q", length) + hashlib.sha256(data).digest())

    def test_same_chunk_and_identical_neighbors(self):
        piece = bytes(range(251)) * 16 + b"x" * 105
        self.assertEqual(len(piece), 4121)
        for count in (1, 2):
            key = self.begin()
            for index in range(count):
                for _ in range(2):
                    self.chunk(key, index * len(piece), piece)
            self.end(key, piece * count)
            self.assertEqual(self.dest.read_bytes(), piece * count)
            self.assertEqual(self.dest.stat().st_mode & 0o777, 0o600)

    def test_conditional_upload(self):
        hello = self.c.hello()
        self.assertEqual(hello["file_put"], "offset-sha256")
        self.assertEqual(hello["file_commit"], "conditional-v1")
        for mutation in ("create", "delete", "replace", "write", "restore", "chmod"):
            with self.subTest(mutation=mutation):
                self.dest.write_bytes(b"OLD")
                if mutation == "create":
                    self.dest.unlink()
                key = self.begin()
                self.chunk(key, 0, b"NEW")
                if mutation == "delete":
                    self.dest.unlink()
                elif mutation == "replace":
                    other = self.root / "other"
                    other.write_bytes(b"OLD")
                    other.replace(self.dest)
                elif mutation == "chmod":
                    self.dest.chmod(0o640)
                elif mutation == "restore":
                    before = self.dest.stat()
                    self.dest.write_bytes(b"EXT")
                    os.utime(self.dest, ns=(before.st_atime_ns, before.st_mtime_ns))
                else:
                    self.dest.write_bytes(b"EXT")
                expected = self.dest.read_bytes() if self.dest.exists() else None
                with self.assertRaisesRegex(RuntimeError, "upload target changed"):
                    self.end(key, b"NEW")
                self.assertEqual(self.dest.read_bytes() if self.dest.exists() else None, expected)
                self.assertFalse(list(self.root.glob(".epass-*")))
                self.end(self.begin(), b"")

    def test_replaced_parent_keeps_both_directories_intact(self):
        folder = self.root / "folder"
        folder.mkdir()
        key = self.begin(args=p.encode_kv([("path", str(folder / "target"))]))
        old = self.root / "old"
        folder.rename(old)
        folder.mkdir()
        with self.assertRaisesRegex(RuntimeError, "upload target changed"):
            self.end(key, b"")
        self.assertFalse(list(old.iterdir()))
        self.assertFalse(list(folder.iterdir()))

    def upload_in_folder(self, legacy):
        args = p.encode_kv([("path", str(self.root / "folder" / "target"))])
        if legacy:
            key = struct.pack("<I", 7)
            self.c.request(p.MSG_FILE_PUT_BEGIN, args, 7)
            self.c.request(p.MSG_FILE_PUT_CHUNK, key + b"NEW")
            self.c.request(p.MSG_FILE_PUT_END, key)
        else:
            key = self.begin(args=args)
            self.chunk(key, 0, b"NEW")
            self.end(key, b"NEW")

    def test_recheck_parent_at_publication(self):
        folder = self.root / "folder"
        moved = self.root / "moved"
        for legacy in (True, False):
            for exists, point in ((False, "publish"), (True, "reserve"), (True, "publish")):
                if legacy and point == "reserve":
                    continue  # A sequential overwrite exchanges both names in one operation.
                with self.subTest(legacy=legacy, exists=exists, point=point):
                    folder.mkdir()
                    if exists:
                        (folder / "target").write_bytes(b"OLD")
                    (folder / ("move-" + point)).touch()
                    with self.assertRaisesRegex(RuntimeError, "upload target changed"):
                        self.upload_in_folder(legacy)
                    self.assertFalse(list(folder.iterdir()))
                    self.assertFalse(list(moved.glob(".epass-*")))
                    self.upload_in_folder(legacy)
                    self.assertEqual((folder / "target").read_bytes(), b"NEW")
                    if exists:
                        self.assertEqual((moved / "target").read_bytes(), b"OLD")
                        (moved / "target").unlink()
                    if point == "reserve":
                        (moved / "move-reserve").unlink()
                    moved.rmdir()
                    (folder / "target").unlink()
                    folder.rmdir()

    def test_concurrent_replacement_after_publish(self):
        folder = self.root / "folder"
        folder.mkdir()
        for legacy in (True, False):
            with self.subTest(legacy=legacy):
                (folder / "target").write_bytes(b"OLD")
                (folder / "replace-after").write_bytes(b"OTHER")
                with self.assertRaisesRegex(RuntimeError, "upload recovery required") as error:
                    self.upload_in_folder(legacy)
                self.assertEqual((folder / "target").read_bytes(), b"OTHER")
                saved, = folder.glob(".epass-usb-*" if legacy else ".epass-saved-*")
                self.assertIn(saved.name, str(error.exception))
                self.assertEqual(saved.read_bytes(), b"OLD")
                saved.unlink()

    def test_sequential_overwrite_keeps_name_visible(self):
        folder = self.root / "folder"
        folder.mkdir()
        (folder / "target").write_bytes(b"OLD")
        (folder / "watch-name").touch()
        self.upload_in_folder(True)
        self.assertEqual((folder / "target").read_bytes(), b"NEW")
        self.assertFalse(list(folder.glob(".epass-*")))

    def test_actual_entry_moved_under_contention(self):
        key = self.begin()
        (self.root / "race-before").write_bytes(b"OTHER")
        with self.assertRaisesRegex(RuntimeError, "upload target changed"):
            self.end(key, b"")
        self.assertEqual(self.dest.read_bytes(), b"OTHER")
        self.assertFalse(list(self.root.glob(".epass-*")))

    def test_recovery_never_overwrites_new_creator(self):
        key = self.begin()
        (self.root / "race-during").write_bytes(b"OTHER")
        with self.assertRaisesRegex(RuntimeError, "upload recovery required") as error:
            self.end(key, b"")
        saved, = self.root.glob(".epass-saved-*")
        self.assertIn(saved.name, str(error.exception))
        self.assertEqual(saved.read_bytes(), b"OLD")
        self.assertEqual(self.dest.read_bytes(), b"OTHER")
        self.end(self.begin(), b"")
        self.assertEqual(saved.read_bytes(), b"OLD")

    def test_publish_failure_restores_original(self):
        key = self.begin()
        (self.root / "fail-publish").touch()
        with self.assertRaisesRegex(RuntimeError, "publish upload"):
            self.end(key, b"")
        self.assertEqual(self.dest.read_bytes(), b"OLD")
        self.assertFalse(list(self.root.glob(".epass-*")))

    def test_cancel_releases_descriptors(self):
        fds = Path(f"/proc/{self.server.pid}/fd")
        self.c.hello()
        before = len(list(fds.iterdir()))
        for i in range(64):
            self.c.request(43, self.begin())
        self.assertEqual(len(list(fds.iterdir())), before)

    def test_stale_and_conflicting_frames(self):
        old, key = self.begin(), self.begin()
        self.assertNotEqual(key, old)
        self.chunk(key, 0, b"data")
        for bad in (old, key[:4] + bytes(8), key[:4] + key[4:7]):
            for typ, suffix in ((41, bytes(8) + b"xx"), (42, bytes(40)), (43, b"")):
                with self.assertRaises(RuntimeError):
                    self.c.request(typ, bad + suffix)
        for offset, data in ((0, b"oops"), (0, b"dat"), (1, b"ata"), (5, b"x"), (4, b"")):
            with self.assertRaises(RuntimeError):
                self.chunk(key, offset, data)
        for typ, data in ((11, b"legacy"), (12, b"")):
            with self.assertRaises(RuntimeError):
                self.c.request(typ, key[:4] + data)
        self.chunk(key, 4, b"ok")
        with self.assertRaises(RuntimeError):
            self.chunk(key, 0, b"data")
        self.end(key, b"dataok")
        self.assertEqual(self.dest.read_bytes(), b"dataok")

    def test_corrupt_length_and_hash(self):
        for length, data in ((2, b"abc"), (3, b"bad")):
            key = self.begin()
            self.chunk(key, 0, b"abc")
            with self.assertRaisesRegex(RuntimeError, "digest"):
                self.end(key, data, length)
            self.assertEqual(self.dest.read_bytes(), b"OLD")
            self.assertFalse(list(self.root.glob(".epass-usb-*")))
        self.end(self.begin(), b"")
        self.assertEqual(self.dest.read_bytes(), b"")

    def test_interleaved_targets_cancel(self):
        a = self.begin()
        self.chunk(a, 0, b"a")
        with self.assertRaisesRegex(RuntimeError, "busy"):
            self.begin(9)
        other = self.root / "other"
        b = self.begin(9, p.encode_kv([("path", str(other))]))
        self.chunk(b, 0, b"b")
        self.c.request(43, a)
        self.assertEqual(self.dest.read_bytes(), b"OLD")
        self.end(b, b"b")
        self.assertEqual(other.read_bytes(), b"b")
        self.end(self.begin(9), b"")

    def test_legacy_part_and_interleaved_uploads(self):
        part = self.root / "target.part"
        part.write_bytes(b"PRIVATE")
        before = part.stat().st_ino
        a, b = struct.pack("<I", 7), struct.pack("<I", 8)
        self.c.request(p.MSG_FILE_PUT_BEGIN, self.args, 7)
        self.assertEqual(part.read_bytes(), b"PRIVATE")
        self.c.request(p.MSG_FILE_PUT_CHUNK, a + b"AAAA")
        with self.assertRaisesRegex(RuntimeError, "busy"):
            self.c.request(p.MSG_FILE_PUT_BEGIN, self.args, 8)
        with self.assertRaises(RuntimeError):
            self.c.request(p.MSG_FILE_PUT_CHUNK, b + b"BB")
        self.c.request(p.MSG_FILE_PUT_END, a)
        with self.assertRaises(RuntimeError):
            self.c.request(p.MSG_FILE_PUT_END, b)
        self.assertEqual(self.dest.read_bytes(), b"AAAA")
        self.assertEqual(part.stat().st_ino, before)
        self.assertEqual(part.read_bytes(), b"PRIVATE")

    def test_aliases_of_target_and_staging(self):
        alias = self.root / "alias"
        alias.symlink_to(self.root, target_is_directory=True)
        other = self.root / "other"
        other.mkdir()
        self.dest.unlink()
        a = self.begin()
        self.chunk(a, 0, b"AA")
        stage, = self.root.glob(".epass-usb-*")
        for name in (self.dest.name, stage.name):
            with self.assertRaisesRegex(RuntimeError, "busy"):
                self.begin(9, p.encode_kv([("path", str(alias / name))]))
        same_name = other / self.dest.name
        b = self.begin(9, p.encode_kv([("path", str(same_name))]))
        self.chunk(b, 0, b"BB")
        self.chunk(a, 2, b"AA")
        self.end(a, b"AAAA")
        self.end(b, b"BB")
        self.assertEqual(self.dest.read_bytes(), b"AAAA")
        self.assertEqual(same_name.read_bytes(), b"BB")
        self.end(self.begin(9, p.encode_kv([("path", str(alias / "target"))])), b"")

    def test_file_operations_during_upload(self):
        folder = self.root / "storage" / "files"
        folder.mkdir(parents=True)
        alias = self.root / "links" / "alias"
        alias.parent.mkdir()
        alias.symlink_to(folder, target_is_directory=True)
        dest = folder / "target"
        dest.write_bytes(b"OLD")
        key = self.begin(args=p.encode_kv([("path", str(alias / "target"))]))
        self.chunk(key, 0, b"AA")
        stage, = folder.glob(".epass-usb-*")
        other = self.root / "other"
        other.write_bytes(b"OTHER")
        for path in (stage, dest, folder, alias, folder.parent, alias.parent):
            with self.assertRaisesRegex(RuntimeError, "busy"):
                self.c.file_rename(str(path), str(other))
            with self.assertRaisesRegex(RuntimeError, "busy"):
                self.c.file_rename(str(other), str(path))
            with self.assertRaisesRegex(RuntimeError, "busy"):
                self.c.file_delete(str(path))
        self.assertEqual(other.read_bytes(), b"OTHER")
        self.assertEqual(dest.read_bytes(), b"OLD")
        unused = self.root / "unused"
        unused.mkdir()
        self.c.file_delete(str(unused))
        self.c.file_rename(str(other), str(self.dest))
        self.c.file_delete(str(self.dest))
        self.chunk(key, 2, b"AA")
        self.end(key, b"AAAA")
        self.c.file_rename(str(dest), str(other))
        self.assertEqual(other.read_bytes(), b"AAAA")
        self.c.file_delete(str(folder))

    def test_mkdir_respects_unpublished_target(self):
        dest = self.root / "new"
        alias = self.root / "alias"
        alias.symlink_to(self.root, target_is_directory=True)
        args = p.encode_kv([("path", str(dest))])
        key = self.begin(args=args)
        self.chunk(key, 0, b"payload")
        for path, parents in ((dest, False), (dest / "sub", True),
                              (alias / dest.name, False)):
            with self.assertRaisesRegex(RuntimeError, "busy"):
                self.c.dir_mkdir(str(path), parents=parents)
            self.assertFalse(dest.exists())
        self.c.dir_mkdir(str(self.root), parents=True)
        self.c.dir_mkdir(str(alias / "sibling"), parents=True)
        self.assertTrue((self.root / "sibling").is_dir())
        self.end(key, b"payload")
        self.assertEqual(dest.read_bytes(), b"payload")
        dest.unlink()
        self.c.request(43, self.begin(args=args))
        self.c.dir_mkdir(str(dest / "sub"), parents=True)
        self.assertTrue((dest / "sub").is_dir())

    def test_another_name_for_open_staging_file(self):
        key = self.begin()
        stage, = self.root.glob(".epass-usb-*")
        link = self.root / "staging-link"
        os.link(stage, link)
        with self.assertRaisesRegex(RuntimeError, "busy"):
            self.begin(9, p.encode_kv([("path", str(link))]))
        with self.assertRaisesRegex(RuntimeError, "busy"):
            self.c.file_rename(str(link), str(self.root / "other"))
        link.unlink()
        self.c.request(p.MSG_PUT_CANCEL_V2, key)
        self.end(self.begin(9), b"")

    def test_parent_link_cannot_be_replaced_by_an_upload(self):
        folder = self.root / "files"
        folder.mkdir()
        link = self.root / "alias"
        link.symlink_to(folder, target_is_directory=True)
        parent = p.encode_kv([("path", str(link))])
        child = p.encode_kv([("path", str(link / "target"))])
        # V2 refuses a symlink as the destination. Legacy reservations still
        # protect an ancestor link in both orders.
        with self.assertRaisesRegex(RuntimeError, "bind upload"):
            self.begin(7, parent)
        key = self.begin(7, child)
        with self.assertRaisesRegex(RuntimeError, "busy"):
            self.c.request(10, parent, 8)
        self.c.request(43, key)
        self.c.request(10, parent, 7)
        with self.assertRaisesRegex(RuntimeError, "busy"):
            self.begin(8, child)
        self.assertTrue(link.is_symlink())
        self.assertEqual(list(folder.iterdir()), [])

    def test_replaced_staging_is_neither_published_nor_deleted(self):
        for cancel in (False, True):
            key = self.begin()
            self.chunk(key, 0, b"upload")
            stage, = self.root.glob(".epass-usb-*")
            stage.unlink()
            stage.write_bytes(b"UNRELATED")
            if cancel:
                self.c.request(p.MSG_PUT_CANCEL_V2, key)
            else:
                with self.assertRaises(RuntimeError):
                    self.end(key, b"upload")
            self.assertEqual(stage.read_bytes(), b"UNRELATED")
            self.assertEqual(self.dest.read_bytes(), b"OLD")
            stage.unlink()

    def test_disconnect_with_active_uploads(self):
        key = self.begin()
        self.chunk(key, 0, b"pending")
        self.c.request(p.MSG_FILE_PUT_BEGIN,
                       p.encode_kv([("path", str(self.root / "legacy"))]), 9)
        self.assertEqual(len(list(self.root.glob(".epass-usb-*"))), 2)
        # Pipe EOF in finish() exercises endpoint teardown with both slots live.

    def test_reenable_before_first_request(self):
        key = self.begin()
        self.c.request(10, p.encode_kv([("path", str(self.root / "legacy"))]), 9)
        # Linux usb_functionfs_event: setup[8], type, padding[3].
        event = struct.Struct("8xB3x")
        os.write(self.ep0, event.pack(5) + event.pack(6))  # SUSPEND, RESUME
        self.chunk(key, 0, b"a")
        os.write(self.ep0, event.pack(2))  # ENABLE can replace a pending DISABLE.
        with self.assertRaisesRegex(RuntimeError, "not found"):
            self.c.request(11, struct.pack("<I", 9) + b"x")
        with self.assertRaisesRegex(RuntimeError, "not found"):
            self.chunk(key, 1, b"x")
        self.assertFalse(list(self.root.glob(".epass-usb-*")))
        self.assertEqual(self.dest.read_bytes(), b"OLD")
        self.end(self.begin(), b"")

    def test_reenable_discards_partial_payload(self):
        # Put a partial second frame in the same pipe write, then wait for
        # the first reply so the prefix is buffered before ENABLE arrives.
        hello = p.Frame(type=p.MSG_HELLO, request_id=7, payload=b"").encode()
        partial = p.Frame(type=41, request_id=8, payload=bytes(4096)).encode()[:32]
        self.c.sent.append(p.MSG_HELLO)
        self.c.write(hello + partial, 0)
        self.c._expect_kv(7)
        os.write(self.ep0, struct.pack("8xB3x", 2))
        self.assertEqual(self.c.hello()["file_put"], "offset-sha256")

    def test_client_first_and_middle_ack(self):
        src = self.root / "src"
        data = os.urandom(2**20 + 123)
        src.write_bytes(data)
        for late in (False, True):
            self.c.drop = {1, 4}
            self.c.chunks = 0
            self.c.late = late
            progress = []
            self.c.file_put(src, str(self.dest), chunk_size=32768, progress=progress.append)
            self.assertEqual(sum(progress), len(data))
            self.assertEqual(self.dest.read_bytes(), data)
            self.assertEqual(self.c.sent.count(41), len(progress) + 2)
            self.c.sent.clear()

    def test_interrupt_at_progress_releases_target(self):
        src = self.root / "src"
        src.write_bytes(b"new")

        def interrupt(count):
            raise KeyboardInterrupt

        with self.assertRaises(KeyboardInterrupt):
            self.c.file_put(src, str(self.dest), progress=interrupt)
        self.assertEqual(self.dest.read_bytes(), b"OLD")
        self.assertEqual(self.c.sent[-1], p.MSG_PUT_CANCEL_V2)
        self.c.file_put(src, str(self.dest))
        self.assertEqual(self.dest.read_bytes(), b"new")

    def test_interrupt_during_send_does_not_append_cancel(self):
        src = self.root / "src"
        src.write_bytes(b"new")
        write = self.c.write

        def interrupt(data, timeout):
            if self.c.sent[-1] == p.MSG_PUT_CHUNK_V2:
                raise KeyboardInterrupt
            return write(data, timeout)

        self.c.write = interrupt
        with self.assertRaises(KeyboardInterrupt):
            self.c.file_put(src, str(self.dest))
        self.assertEqual(self.c.sent, [p.MSG_HELLO, p.MSG_PUT_BEGIN_V2, p.MSG_PUT_CHUNK_V2])
        self.assertEqual(self.dest.read_bytes(), b"OLD")

    def test_no_blind_retry(self):
        src = self.root / "src"
        src.write_bytes(b"new")
        self.c.drop = {1, 2}
        with self.assertRaises(client.usb.core.USBTimeoutError):
            self.c.file_put(src, str(self.dest))
        self.assertEqual(self.c.sent.count(41), 2)
        self.assertEqual(self.dest.read_bytes(), b"OLD")

    def test_timeout_budget_and_partial_reply(self):
        src = self.root / "src"
        src.write_bytes(b"payload")
        self.c._timeout = 300_000
        read = self.c.read

        def split_ack(size, timeout):
            if self.c.sent[-1] == p.MSG_PUT_CHUNK_V2:
                self.assertEqual(timeout, 60_000)
                if self.c._rxbuf:
                    raise client.usb.core.USBTimeoutError("partial ACK")
                return read(8, timeout)
            self.assertEqual(timeout, 300_000)
            return read(size, timeout)

        self.c.read = split_ack
        with self.assertRaises(client.usb.core.USBTimeoutError):
            self.c.file_put(src, str(self.dest))
        self.assertEqual(self.c.sent, [p.MSG_HELLO, p.MSG_PUT_BEGIN_V2, p.MSG_PUT_CHUNK_V2])
        self.assertEqual(self.dest.read_bytes(), b"OLD")

    def test_old_device(self):
        src = self.root / "src"
        src.write_bytes(b"abab")
        self.c.hello = lambda: {"version": "1"}
        self.c.file_put(src, str(self.dest), chunk_size=2)
        self.assertEqual(self.dest.read_bytes(), b"abab")
        self.assertEqual(self.c.sent, [10, 11, 11, 12])
        self.c.drop = {3}
        with self.assertRaises(client.usb.core.USBTimeoutError):
            self.c.file_put(src, str(self.dest))
        self.assertEqual(self.c.sent[-2:], [10, 11])

    @unittest.skipUnless("UPLOAD_IDLE_SECONDS" in os.environ, "set matching server expiry")
    def test_idle_during_other_traffic(self):
        delay = float(os.environ["UPLOAD_IDLE_SECONDS"])
        key = self.begin()
        self.chunk(key, 0, b"a")
        path, = self.root.glob(".epass-usb-*")
        active = self.begin(8, p.encode_kv([("path", str(self.root / "live"))]))
        for offset in range(4):
            time.sleep(delay * .32)
            self.chunk(active, offset, b"b")
        self.assertFalse(path.exists())
        self.end(active, b"bbbb")
        with self.assertRaises(RuntimeError):
            self.chunk(key, 1, b"c")

    @unittest.skipUnless("UPLOAD_IDLE_SECONDS" in os.environ, "set matching server expiry")
    def test_idle_incomplete_frame(self):
        delay = float(os.environ["UPLOAD_IDLE_SECONDS"])
        self.begin(9)
        path, = self.root.glob(".epass-usb-*")
        self.c.write(p.Frame(type=41, request_id=9, payload=bytes(32)).encode()[:16], 0)
        time.sleep(delay * 1.2)
        self.assertFalse(path.exists())
        self.assertEqual(self.dest.read_bytes(), b"OLD")

    @unittest.skipUnless("UPLOAD_IDLE_SECONDS" in os.environ, "set matching server expiry")
    def test_idle_connection(self):
        delay = float(os.environ["UPLOAD_IDLE_SECONDS"])
        key = self.begin()
        self.chunk(key, 0, b"unpublished")
        path, = self.root.glob(".epass-usb-*")
        started = time.monotonic()
        time.sleep(delay * .9)
        self.assertTrue(path.exists())
        while path.exists() and time.monotonic() - started < delay + 2:
            time.sleep(.05)
        self.assertFalse(path.exists())
        print(f"idle cleanup after {time.monotonic() - started:.2f}s, connection open")
        self.assertEqual(self.dest.read_bytes(), b"OLD")
        with self.assertRaises(RuntimeError):
            self.end(key, b"unpublished")
        fresh = self.begin()
        self.chunk(fresh, 0, b"retry")
        self.end(fresh, b"retry")
        self.assertEqual(self.dest.read_bytes(), b"retry")


if __name__ == "__main__":
    unittest.main()
