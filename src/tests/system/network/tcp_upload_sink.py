#!/usr/bin/env python3
# Copyright 2026, Thomas Lindell, tlindell@gmail.com.
# SPDX-License-Identifier: MIT
"""Peer for tcp_parallel_upload_test: reads every connection to its end and
closes it. Run it on the other machine:

    tcp_upload_sink.py [--bind ADDRESS] PORT

It prints one line per connection (peer, bytes, seconds) to standard output.
With --on-first-peer COMMAND, COMMAND is started once with the address of the
first peer appended, and stopped when the sink is; this is used to measure
the peer's answer times to ping while it uploads.
"""

import argparse
import shlex
import socket
import subprocess
import sys
import threading
import time


def serve(connection, peer):
    start = time.monotonic()
    total = 0
    buffer = bytearray(256 * 1024)
    try:
        while True:
            count = connection.recv_into(buffer)
            if count == 0:
                break
            total += count
    except OSError as error:
        print(f"{peer[0]}:{peer[1]} error {error} after {total} bytes",
            flush=True)
    finally:
        connection.close()
    print(f"{peer[0]}:{peer[1]} {total} bytes {time.monotonic() - start:.3f} s",
        flush=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--bind", default="")
    parser.add_argument("--on-first-peer")
    parser.add_argument("port", type=int)
    arguments = parser.parse_args()

    family = socket.AF_INET6 if ":" in arguments.bind else socket.AF_INET
    listener = socket.socket(family, socket.SOCK_STREAM)
    listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    listener.bind((arguments.bind, arguments.port))
    listener.listen(1024)

    helper = None
    try:
        while True:
            connection, peer = listener.accept()
            if arguments.on_first_peer and helper is None:
                helper = subprocess.Popen(
                    shlex.split(arguments.on_first_peer) + [peer[0]])
            threading.Thread(target=serve, args=(connection, peer),
                daemon=True).start()
    except KeyboardInterrupt:
        pass
    finally:
        if helper is not None:
            helper.terminate()


if __name__ == "__main__":
    sys.exit(main())
