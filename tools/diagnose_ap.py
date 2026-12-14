"""Capture AP association failures without collecting Wi-Fi credentials.

Optionally flash a prepared build, then immediately capture the same USB port.
Run with the phone disconnected first; associate it once capture is ready.
"""
import argparse
from pathlib import Path
import re
import subprocess
import sys
import time

import serial

ANSI = re.compile(r'\x1b\[[0-?]*[ -/]*[@-~]')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--port', default='COM19')
    parser.add_argument('--build-dir')
    parser.add_argument('--seconds', type=int, default=180)
    parser.add_argument('--stop-connected', action='store_true',
                        help='Capture final stack usage and close after STA settings are saved')
    args = parser.parse_args()
    if args.build_dir:
        subprocess.run([
            sys.executable, '-m', 'west', 'flash', '-d', args.build_dir,
            '--esp-device', args.port, '--reset-type', 'watchdog-reset',
            '--esp-no-progress',
        ], check=True)

    output = Path(__file__).resolve().parents[1] / 'validation' / 'ap-diagnostic.log'
    port = serial.Serial(port=None, baudrate=115200, timeout=0.1, write_timeout=2)
    port.port, port.dtr, port.rts = args.port, False, False
    deadline = time.monotonic() + 10
    while True:
        try:
            port.open()
            break
        except serial.SerialException:
            if time.monotonic() >= deadline:
                raise
            time.sleep(0.25)

    deadline = time.monotonic() + args.seconds
    next_query = time.monotonic() + 3
    query_count, queries_enabled = 0, True
    all_text = ''
    connected_captured = False
    print('AP diagnostic capture ready; no credential commands are sent.', flush=True)
    try:
        with output.open('w', encoding='utf-8') as log:
            def record(text):
                print(text, end='', flush=True)
                log.write(text)
                log.flush()

            while time.monotonic() < deadline:
                try:
                    data = port.read(max(1, port.in_waiting))
                except serial.SerialException as exc:
                    record('\nUSB disconnected: ' + str(exc) + '\n')
                    break
                if data:
                    text = data.decode('utf-8', errors='replace')
                    all_text += text
                    record(ANSI.sub('', text))
                    if queries_enabled and any(marker in all_text.lower() for marker in
                            ['fatal error', 'stack check fail', 'stack overflow', 'cpu halted']):
                        queries_enabled = False
                        deadline = min(deadline, time.monotonic() + 3)
                    if (args.stop_connected and not connected_captured and
                            'wifi_state=connected saved=1 current_saved=1' in all_text):
                        connected_captured = True
                        queries_enabled = False
                        try:
                            port.write(b'\rkernel thread stacks\r')
                        except serial.SerialException as exc:
                            record('\nFinal stack query failed: ' + str(exc) + '\n')
                        deadline = min(deadline, time.monotonic() + 5)
                if queries_enabled and time.monotonic() >= next_query:
                    command = b'\rkernel thread stacks\r' if query_count % 3 == 0 else b'\rs3 wifi\r'
                    try:
                        port.write(command)
                    except serial.SerialException as exc:
                        record('\nUSB query failed: ' + str(exc) + '\n')
                        queries_enabled = False
                        deadline = min(deadline, time.monotonic() + 3)
                    query_count += 1
                    next_query = time.monotonic() + 10
    finally:
        port.close()
    print('\nCapture closed:', output, flush=True)


if __name__ == '__main__':
    main()
