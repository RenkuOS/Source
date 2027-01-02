#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# RenkuOS PCH I2C, run_pch_i2c_tests.py
# Build the transfer routines against a simulated controller. No device access.

import os
from pathlib import Path
import subprocess
import tempfile


def main():
    tests = Path(__file__).resolve().parent
    driver = tests.parents[4] / "add-ons/kernel/busses/i2c/pch"
    code = (driver / "pch_i2c.cpp").read_text(encoding="utf-8")
    start = code.index("static status_t\nset_enabled(")
    # Only the driver settings reader needs the kernel's settings database.
    settings = code.index("static void\nload_fault_injection(", start)
    resume = code.index("static void\nmaybe_inject_fault(", settings)
    end = code.index("static acpi_status\npch_i2c_scan_parse_callback", start)
    with tempfile.TemporaryDirectory() as directory:
        output = Path(directory)
        (output / "pch_transfer_core.h").write_text(
            code[start:settings] + code[resume:end], encoding="utf-8"
        )
        binary = output / ("transfer.exe" if os.name == "nt" else "transfer")
        subprocess.run([
            os.environ.get("CXX", "c++"), "-std=c++17", "-Wall", "-Wextra",
            "-Werror", "-Wshadow", "-Wformat=2", "-I", str(driver),
            "-I", directory, str(tests / "pch_i2c_transfer_test.cpp"),
            "-o", str(binary)
        ], check=True)
        subprocess.run([str(binary)], check=True, timeout=10)


if __name__ == "__main__":
    main()

# end of run_pch_i2c_tests.py
