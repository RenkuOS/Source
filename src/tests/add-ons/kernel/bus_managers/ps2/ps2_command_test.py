#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# RenkuOS PS/2, ps2_command_test.py
# Compile the real command and receive functions against a deterministic
# host controller. This runner neither touches the kernel nor probes ports.
import os
from pathlib import Path
import subprocess
import tempfile


def function(source, name):
    signature = source.index("\n" + name + "(")
    start = source.rindex("\n", 0, signature) + 1
    return source[start:source.index("\n}", signature) + 2]


def main():
    tests = Path(__file__).resolve().parent
    driver = tests.parents[4] / "add-ons/kernel/bus_managers/ps2"
    header = (driver / "ps2_dev.h").read_text(encoding="utf-8")
    common = (driver / "ps2_common.cpp").read_text(encoding="utf-8")
    device = (driver / "ps2_dev.cpp").read_text(encoding="utf-8")
    flags = [line for line in header.splitlines()
             if line.startswith(("#define PS2_FLAG_", "#define PS2_DEVICE_"))]
    code = [function(common, name) for name in
            ("ps2_should_poll", "ps2_ignore_interrupts", "ps2_wait_write",
             "ps2_receive_byte", "ps2_interrupt", "ps2_command_timer",
             "ps2_keyboard_timer")]
    code.insert(0, function(device, "ps2_dev_handle_int"))
    send = function(device, "standard_command_timeout")
    with tempfile.TemporaryDirectory() as directory:
        path = Path(directory)
        (path / "flags.inc").write_text("\n".join(flags), encoding="utf-8")
        (path / "command.inc").write_text("\n\n".join(code), encoding="utf-8")
        (path / "send.inc").write_text(send, encoding="utf-8")
        binary = path / ("command.exe" if os.name == "nt" else "command")
        fixture = tests / "ps2_command_test.cpp"
        for extra in ([], ["-DTRACE_PS2_DEV"]):
            subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-O2",
                            "-Wall", "-Wextra", "-Werror", "-Wshadow",
                            "-Wformat=2", *extra, "-I", str(driver),
                            "-I", directory, str(fixture), "-o", str(binary)],
                           check=True)
            result = subprocess.run([str(binary)], check=True, timeout=10,
                                    stdout=subprocess.PIPE, text=True)
            if extra:
                for trace in ("0xf2 ACK after", "NACK after",
                              "missing 1 reply", "rx 0xab", "rx 0x83"):
                    if trace not in result.stdout:
                        raise RuntimeError("Missing command trace: " + trace)
            mode = "trace" if extra else "normal"
            print(result.stdout.splitlines()[-1], mode)


if __name__ == "__main__":
    main()

# end of ps2_command_test.py
