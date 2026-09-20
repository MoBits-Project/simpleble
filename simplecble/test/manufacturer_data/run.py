#!/usr/bin/env python3
"""Compile and test the actual manufacturer_data_get wrapper without Bluetooth."""
import argparse
import hashlib
import os
from pathlib import Path
import shlex
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source', type=Path, help='alternate complete peripheral.cpp for baseline reproduction')
    parser.add_argument('--monitor-copy', action='store_true', help='record and block oversized memcpy (safe old-source reproduction)')
    parser.add_argument('--sanitize', action='store_true', help='enable AddressSanitizer and UndefinedBehaviorSanitizer')
    args = parser.parse_args()
    here = Path(__file__).resolve().parent
    simplecble = here.parents[1]
    source = args.source or simplecble / 'src/peripheral.cpp'
    text = source.read_text()
    start = text.index('simpleble_err_t simpleble_peripheral_manufacturer_data_get(')
    end = text.index('\nsimpleble_err_t simpleble_peripheral_read(', start)
    function = text[start:end]
    print('Actual source:', source, flush=True)
    print('Function SHA256:', hashlib.sha256(function.encode()).hexdigest(), flush=True)
    print('Copy monitor:', args.monitor_copy, 'Sanitizers:', args.sanitize, flush=True)
    with tempfile.TemporaryDirectory(prefix='simplecble-manufacturer-test-') as tmp:
        directory = Path(tmp)
        (directory / 'manufacturer_data_get.inc').write_text(function)
        binary = directory / 'manufacturer_data_test'
        command = shlex.split(os.environ.get('CXX', 'c++')) + [
            '-std=c++17', '-Wall', '-Wextra', '-Werror', '-g',
            '-I', str(simplecble / 'include'), '-I', str(directory),
            str(here / 'manufacturer_data_test.cpp'), '-o', str(binary)]
        if args.monitor_copy:
            command.append('-DMOBITS_MONITOR_COPY=1')
        if args.sanitize:
            command.extend(['-fsanitize=address,undefined', '-fno-omit-frame-pointer'])
        subprocess.run(command, check=True, timeout=45)
        result = subprocess.run([str(binary)], timeout=10)
        return result.returncode


if __name__ == '__main__':
    raise SystemExit(main())
