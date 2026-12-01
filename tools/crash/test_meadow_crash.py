import io
import os
import struct
import sys
import tempfile
import unittest
import zlib
from contextlib import redirect_stdout

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import meadow_crash as mc


def make_record(magic=mc.RECORD_MAGIC, sequence=7, status=0x17, log_length=100, core_length=200, good_crc=True):
    registers = list(range(mc.REGISTER_COUNT))
    registers[34] = 0x0818A044  # PC
    values = ([magic, mc.RECORD_VERSION_NUMBER, mc.RECORD_SIZE, 0, sequence,
               2, 999, 57, 23, 0x3037ADD7,
               status, 0, 54387,
               0x00010400, 0x40000000, 0, 0, 0, 0, 3, 0x80, 0, 0]
              + registers
              + [11, 11, b"hcom_main", b"hcom_main", b"", 0, b"panic", log_length, core_length])
    data = bytearray(struct.pack(mc.RECORD_FORMAT, *values))
    crc = zlib.crc32(bytes(data)) & 0xFFFFFFFF
    if not good_crc:
        crc ^= 1
    data[8:12] = struct.pack("<I", crc)
    return bytes(data)


class RecordTests(unittest.TestCase):
    def test_size_matches_c_layout(self):
        # sizeof(meadow_os_crash_record_t) on the board, as reported in its 'length' field.
        self.assertEqual(mc.RECORD_SIZE, 516)

    def test_decode_valid(self):
        record = mc.decode_record(make_record())
        self.assertTrue(record["valid"])
        self.assertFalse(record["processed"])
        self.assertEqual(record["sequence"], 7)
        self.assertEqual(record["task_name"], "hcom_main")
        self.assertEqual(record["message"], "panic")
        self.assertEqual(record["registers"][34], 0x0818A044)
        self.assertEqual(record["os_hash"], 0x3037ADD7)

    def test_bad_crc_is_invalid(self):
        self.assertFalse(mc.decode_record(make_record(good_crc=False))["valid"])

    def test_processed_record_is_valid_without_crc(self):
        data = bytearray(make_record())
        data[0:4] = struct.pack("<I", mc.RECORD_MAGIC_DONE)
        record = mc.decode_record(bytes(data))
        self.assertTrue(record["valid"])
        self.assertTrue(record["processed"])

    def test_power_on_noise_is_invalid(self):
        noise = bytes((i * 37 + 11) & 0xFF for i in range(mc.RECORD_SIZE))
        self.assertFalse(mc.decode_record(noise)["valid"])

    def test_read_record_version(self):
        text = "Meadow.OS crash record 7\n\nOS version:   2.999.57.23 (build hash 3037add7)\nUptime: 1 ms\n"
        self.assertEqual(mc.read_record_version(text), ("2.999.57.23", "3037add7"))
        with self.assertRaises(mc.CrashError):
            mc.read_record_version("nothing here")


class FileTests(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.TemporaryDirectory()
        for name in ["os-2-record.txt", "os-2-log.txt", "os-10-record.txt", "os-10-core.elf", "esp-coredump-1.bin", "meadow.error"]:
            with open(os.path.join(self.dir.name, name), "w") as file:
                file.write("x")

    def tearDown(self):
        self.dir.cleanup()

    def test_crashes_in(self):
        crashes = mc.crashes_in(self.dir.name)
        self.assertEqual(sorted(crashes), [2, 10])
        self.assertEqual(sorted(crashes[10]), ["core", "record"])

    def test_find_crash_defaults_to_highest(self):
        self.assertEqual(mc.find_crash(self.dir.name, None)[0], 10)
        with self.assertRaises(mc.CrashError):
            mc.find_crash(self.dir.name, 5)

    def test_gdb_command(self):
        command = mc.gdb_command("k.elf", "u.elf", "c.elf", True, ["thread apply all bt"])
        self.assertEqual(command[:2], [mc.GDB, "-batch"])
        self.assertIn("core-file c.elf", command)
        self.assertIn("add-symbol-file u.elf", command)
        self.assertEqual(command[-1], "thread apply all bt")


class DtcmTests(unittest.TestCase):
    def test_dtcm_dump_extracts_log_and_core(self):
        dump = bytearray(mc.DTCM_SIZE)
        dump[mc.LOG_OFFSET:mc.LOG_OFFSET + 100] = b"L" * 100
        dump[mc.CORE_OFFSET:mc.CORE_OFFSET + 200] = b"\x7fELF" + b"C" * 196
        dump[mc.RECORD_OFFSET:mc.RECORD_OFFSET + mc.RECORD_SIZE] = make_record()
        with tempfile.TemporaryDirectory() as out:
            path = os.path.join(out, "dtcm.bin")
            with open(path, "wb") as file:
                file.write(dump)
            with redirect_stdout(io.StringIO()) as printed:
                self.assertEqual(mc.main(["dtcm", "--dump", path, "--out", out]), 0)
            self.assertIn("Crash record 7", printed.getvalue())
            with open(os.path.join(out, "dtcm-7-log.txt"), "rb") as file:
                self.assertEqual(file.read(), b"L" * 100)
            with open(os.path.join(out, "dtcm-7-core.elf"), "rb") as file:
                self.assertEqual(len(file.read()), 200)

    def test_dtcm_dump_without_record(self):
        with tempfile.TemporaryDirectory() as out:
            path = os.path.join(out, "dtcm.bin")
            with open(path, "wb") as file:
                file.write(bytes(mc.DTCM_SIZE))
            with redirect_stdout(io.StringIO()):
                self.assertEqual(mc.main(["dtcm", "--dump", path, "--out", out]), 1)


if __name__ == "__main__":
    unittest.main()
