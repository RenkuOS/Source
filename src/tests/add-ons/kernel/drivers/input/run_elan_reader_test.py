#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# RenkuOS ELAN, run_elan_reader_test.py
# Test the read loop with a simulated clock, input line and I2C read.
# Leave the kernel and the installed input server alone.
import os
from pathlib import Path
import subprocess
import tempfile


def section(source, start, end):
    first = source.index(start)
    return source[first:source.index(end, first)]


def main():
    tests = Path(__file__).resolve().parent
    src = tests.parents[4]
    driver = src / "add-ons/kernel/drivers/input/i2c_elan"
    source = (driver / "ELANDevice.cpp").read_text(encoding="utf-8")
    header = (driver / "ELANDevice.h").read_text(encoding="utf-8")
    events = (src.parent
              / "headers/private/input/keyboard_mouse_driver.h").read_text(
        encoding="utf-8")
    constants = section(source, "#define ETP_MAX_FINGERS",
                        "ELANDevice::ELANDevice(")
    movement = section(events, "#define B_ONE_FINGER", "} touchpad_movement;")
    first = header.rindex("\n", 0, header.index("fPattern;"))
    state = header[first:header.index("touchpad_specs", first)]
    reader = section(source, "status_t\nELANDevice::_ReadReport(",
                     "//\t#pragma mark - I2C")
    with tempfile.TemporaryDirectory() as directory:
        output = Path(directory)
        (output / "movement.inc").write_text(
            constants + movement + "} touchpad_movement;\n", encoding="utf-8")
        (output / "state.inc").write_text(state, encoding="utf-8")
        (output / "reader.inc").write_text(reader, encoding="utf-8")
        binary = output / ("reader.exe" if os.name == "nt" else "reader")
        subprocess.run([
            os.environ.get("CXX", "c++"), "-std=c++17", "-O2", "-Wall",
            "-Wextra", "-Werror", "-Wshadow", "-Wformat=2",
            "-I", str(driver), "-I", directory,
            str(tests / "elan_reader_test.cpp"), "-o", str(binary)
        ], check=True)
        subprocess.run([str(binary)], check=True, timeout=10)


if __name__ == "__main__":
    main()

# end of run_elan_reader_test.py
