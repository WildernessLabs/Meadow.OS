"""Record serial ports in the background for a whole test, across board resets.

A board reset removes its USB port, so each port is looked up again and reopened when it returns.
Lines carry the host time, so the syslog, the ESP32 console and the test output can be lined up."""

import threading
import time

import serial

from station_common import now, redact


class Capture:
    def __init__(self, path, find_port, name):
        self.path, self.find_port, self.name = path, find_port, name
        self.received = 0
        self.stopping = threading.Event()
        self.thread = threading.Thread(target=self.record, daemon=True)

    def start(self):
        self.thread.start()
        return self

    def stop(self):
        self.stopping.set()
        self.thread.join(timeout=10)

    def record(self):
        with open(self.path, "a", encoding="utf-8") as output:

            def write(text):
                output.write(f"{now().isoformat(timespec='milliseconds')} {redact(text)}\n")
                output.flush()

            while not self.stopping.is_set():
                port = self.find_port()
                if not port:
                    self.stopping.wait(0.5)
                    continue
                pending = b""
                try:
                    with serial.Serial(port, 115200, timeout=0.2) as connection:
                        write(f"--- {self.name}: opened {port}")
                        while not self.stopping.is_set():
                            data = connection.read(4096)
                            self.received += len(data)
                            *lines, pending = (pending + data).split(b"\n")
                            for line in lines:
                                write(line.decode("utf-8", "replace").rstrip("\r"))
                except (OSError, serial.SerialException) as ex:
                    write(f"--- {self.name}: port lost ({type(ex).__name__})")
                    time.sleep(0.2)
                if pending:
                    write(pending.decode("utf-8", "replace"))
