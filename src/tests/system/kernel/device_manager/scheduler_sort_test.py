#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# RenkuOS device manager, scheduler_sort_test.py
# Exercise the production elevator with terminal operations and valid runs.
# This fixture stops before device dispatch and request completion.
import os
from pathlib import Path
import subprocess
import tempfile


def main():
    root = Path(__file__).resolve().parents[5]
    scheduler = root / "src/system/kernel/device_manager/IOSchedulerSimple.cpp"
    source = scheduler.read_text(encoding="utf-8")
    begin = source.index("struct OperationComparator {")
    end = source.index("\nstatus_t\nIOSchedulerSimple::_Scheduler()", begin)
    with tempfile.TemporaryDirectory() as directory:
        output = Path(directory)
        (output / "sort.inc").write_text(source[begin:end], encoding="utf-8")
        # Supply the host type definitions used by the real intrusive list.
        (output / "SupportDefs.h").write_text(
            "#include <cassert>\n#define ASSERT assert\n", encoding="ascii")
        test = Path(__file__).with_name("scheduler_sort_test.cpp")
        binary = output / ("sort_test.exe" if os.name == "nt" else "sort_test")
        subprocess.run([os.environ.get("CXX", "g++"), "-std=c++17", "-Wall",
                        "-Wextra", "-Werror", "-Wconversion", "-Wshadow", "-O2",
                        "-I", str(output), "-I", str(root / "headers/private"),
                        str(test), "-o", str(binary)], check=True)
        subprocess.run([str(binary)], check=True, timeout=10)


if __name__ == "__main__":
    main()
# end of scheduler_sort_test.py
