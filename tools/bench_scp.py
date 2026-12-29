"""Measure both directions of the UART bridge with the laptop's OpenSSH client."""

import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile
import time
import uuid


def transfer(label, command, size):
    print(f"\n{label}", flush=True)
    start = time.monotonic()
    result = subprocess.run(command, stderr=subprocess.PIPE, text=True, errors="replace")
    elapsed = time.monotonic() - start
    if result.returncode:
        raise SystemExit("\n".join(result.stderr.splitlines()[-12:]))

    # OpenSSH starts this timer after authentication. Ignore the SSH byte
    # counts because they include protocol traffic in both directions.
    match = re.search(r"Transferred: .*? in ([\d.,]+) seconds", result.stderr)
    seconds = float(match[1].replace(",", ".")) if match else 0
    note = ""
    if seconds <= 0:
        seconds = elapsed
        note = " (includes login time)"
    print(f"{size / 1024 / seconds:.1f} KiB/s in {seconds:.1f} s{note}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("target", help="SSH login, e.g. qnxuser@192.168.4.1")
    parser.add_argument("-P", type=int, default=2222, help="SoftAP relay (2222) or direct SSH (-P 22)")
    parser.add_argument("-O", action="store_true", help="Use legacy SCP instead of SFTP")
    parser.add_argument("--mib", type=int, choices=range(1, 17), default=2)
    parser.add_argument("--limit", type=int, help="Optional scp bandwidth limit in Kbit/s")
    args = parser.parse_args()
    if not re.fullmatch(r"\w[\w.-]*@\w[\w.-]*", args.target) or not 1 <= args.P <= 65535:
        parser.error("Expected user@host and a TCP port between 1 and 65535")
    if args.limit is not None and args.limit <= 0:
        parser.error("Use a positive limit")

    scp = ["scp", "-v", "-P", str(args.P), "-o", "Compression=no"]
    if args.O:
        scp.append("-O")
    if args.limit:
        scp.extend(["-l", str(args.limit)])
    # Only the generated name goes into the remote shell command.
    remote = "/tmp/pppos-bench-" + uuid.uuid4().hex
    endpoint = f"{args.target}:{remote}"
    size = args.mib * 1024 * 1024
    with tempfile.TemporaryDirectory() as folder:
        src = Path(folder, "upload.bin")
        dst = Path(folder, "download.bin")
        src.write_bytes(os.urandom(size))
        print(f"Testing {args.mib} MiB via {endpoint} on TCP port {args.P}. "
              "SSH may ask for a password three times.", flush=True)
        try:
            transfer("Laptop -> KR260", [*scp, str(src), endpoint], size)
            transfer("KR260 -> laptop", [*scp, endpoint, str(dst)], size)
            if src.read_bytes() != dst.read_bytes():
                raise SystemExit("FAIL: downloaded file differs")
            print("PASS: identical files", flush=True)
        finally:
            cleanup = subprocess.run(["ssh", "-p", str(args.P), args.target, "rm", "-f", remote])
            if cleanup.returncode:
                print(f"Could not remove the benchmark file {remote} on KR260.")


if __name__ == "__main__":
    main()
