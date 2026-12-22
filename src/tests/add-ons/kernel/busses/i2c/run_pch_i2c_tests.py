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
    header = (driver / "pch_i2c.h").read_text(encoding="utf-8")
    acpi = (driver / "pch_i2c_acpi.cpp").read_text(encoding="utf-8")
    version = header.index("enum pch_version {")
    version_end = header.index("\n};", version) + 3
    devices = acpi.index("static const struct {")
    devices_end = acpi.index("struct pch_i2c_region_context")
    resources = header.index("struct pch_i2c_crs {")
    resource_end = header.index("\n};", resources) + 3
    start = code.index("static status_t\nenable_device(")
    end = code.index("static acpi_status\npch_i2c_scan_parse_callback", start)
    with tempfile.TemporaryDirectory() as directory:
        output = Path(directory)
        (output / "pch_resources.h").write_text(
            header[version:version_end] + "\n" + acpi[devices:devices_end]
            + header[resources:resource_end], encoding="utf-8"
        )
        (output / "pch_transfer_core.h").write_text(code[start:end], encoding="utf-8")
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
