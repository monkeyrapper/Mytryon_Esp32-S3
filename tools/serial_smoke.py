"""Run hardware checks over the USB debug console; close idf.py monitor first."""

import argparse
import json
from pathlib import Path
import re
import time
import serial


ANSI = re.compile(r'\x1b\[[0-?]*[ -/]*[@-~]')


class Console:
    def __init__(self, port):
        self.port = port
        self.transcript = []
        self.serial = None
        self.open()

    def open(self):
        self.serial = serial.Serial(port=None, baudrate=115200, timeout=0.1, write_timeout=2)
        self.serial.dtr = False
        self.serial.rts = False
        self.serial.port = self.port
        self.serial.open()

    def capture(self, expected, timeout=15):
        started = last_data = time.monotonic()
        data = b''
        while time.monotonic() - started < timeout:
            chunk = self.serial.read(4096)
            if chunk:
                data += chunk
                last_data = time.monotonic()
            clean = ANSI.sub('', data.decode('utf-8', errors='replace')).replace('\r', '')
            if re.search(expected, clean) and time.monotonic() - last_data > 0.25:
                self.transcript.append(clean)
                return clean
        self.transcript.append(data.decode('utf-8', errors='replace'))
        raise RuntimeError(f'Timeout waiting for {expected!r}: {self.transcript[-1][-1800:]}')

    def command(self, command, expected, timeout=15):
        self.transcript.append('\n>>> ' + command + '\n')
        self.serial.write((command + '\r').encode('ascii'))
        self.serial.flush()
        return self.capture(expected, timeout)

    def reboot(self, period):
        self.serial.write(b'reboot\r')
        time.sleep(1)
        try:
            return self.capture(r'READY period_ms=' + str(period), 15)
        except serial.SerialException:
            self.serial.close()
            deadline = time.monotonic() + 15
            while time.monotonic() < deadline:
                try:
                    self.open()
                    break
                except serial.SerialException:
                    time.sleep(0.3)
            else:
                raise RuntimeError('USB did not reconnect')
            return self.command('sample status', r'period_ms=' + str(period))

    def close(self):
        if self.serial:
            self.serial.close()


def memory_values(text):
    free = int(re.search(r'^psram:.*? free=(\d+)', text, re.M).group(1))
    held = int(re.search(r'held_psram_bytes=(\d+)', text).group(1))
    return free, held


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--port', default='COM19')
    parser.add_argument('--with-reboot', action='store_true', help='Verify NVS reload; restore original period afterwards')
    parser.add_argument('--web-check', action='store_true', help='Also request on-board HTTP checks')
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    out = root / 'build' / 'validation'
    out.mkdir(parents=True, exist_ok=True)
    console = Console(args.port)
    owned_buffer = False
    original_period = None
    original_running = False
    saved = False
    checks = []
    try:
        console.command('', r's3>')
        info = console.command('info', r'uptime_ms=\d+ tasks=\d+')
        assert 'chip=esp32s3' in info and 'flash_bytes=16777216' in info
        assert 'psram_bytes=8388608' in info and 'psram_initialized=yes' in info
        checks.append('chip, Flash and PSRAM capacity')
        initial = console.command('sample status', r'sampling=\w+ period_ms=\d+ samples=\d+')
        original_period = int(re.search(r'period_ms=(\d+)', initial).group(1))
        original_running = 'sampling=running' in initial
        before, held = memory_values(console.command('mem', r'held_psram_bytes=\d+'))
        assert held == 0, 'Release the existing experimental buffer before running checks'
        console.command('alloc 0', r'Usage: alloc')
        console.command('alloc 4097', r'Usage: alloc')
        console.command('alloc 4294967296', r'Usage: alloc')
        console.command('alloc 256', r'allocated_bytes=262144')
        owned_buffer = True
        allocated, held = memory_values(console.command('mem', r'held_psram_bytes=262144'))
        assert held == 262144 and before - allocated >= 262144
        console.command('alloc 128', r'buffer already allocated')
        console.command('test 256', r'TEST PASS bytes=262144 patterns=2.*temporary_buffer=released')
        tested, held = memory_values(console.command('mem', r'held_psram_bytes=262144'))
        assert held == 262144 and abs(tested - allocated) < 8192
        console.command('free', r'released_bytes=262144')
        owned_buffer = False
        released, held = memory_values(console.command('mem', r'held_psram_bytes=0'))
        assert held == 0 and released - allocated >= 262144
        console.command('free', r'released_bytes=0')
        checks.append('PSRAM allocation, two-pattern verification, release, invalid input and repeated operations')
        console.command('sample period 200', r'period_ms=200')
        console.command('sample start', r'sampling=running')
        time.sleep(0.7)
        running = console.command('sample status', r'samples=\d+')
        assert int(re.search(r'samples=(\d+)', running).group(1)) > 0
        console.command('sample stop', r'sampling=stopped')
        time.sleep(0.3)
        stopped1 = console.command('sample status', r'sampling=stopped')
        time.sleep(0.5)
        stopped2 = console.command('sample status', r'sampling=stopped')
        assert re.search(r'samples=(\d+)', stopped1).group(1) == re.search(r'samples=(\d+)', stopped2).group(1)
        console.command('sample period 0', r'Usage: sample')
        unchanged = console.command('sample status', r'period_ms=200')
        assert 'sampling=stopped' in unchanged
        checks.append('FreeRTOS sample start, pause, period update and rejected invalid period')
        if args.web_check:
            console.command('webcheck', r'HTTP CHECK PASS', timeout=30)
            checks.append('on-board HTTP page, status and PSRAM test routes over TCP loopback')
        if args.with_reboot:
            console.command('sample period 700', r'period_ms=700')
            console.command('save', r'saved_period_ms=700')
            saved = True
            console.reboot(700)
            console.command('sample status', r'period_ms=700')
            checks.append('NVS period persistence across reboot')
        for check in checks:
            print('PASS ' + check)
        (out / 'hardware_checks.json').write_text(json.dumps({'port': args.port, 'checks': checks}, indent=2), encoding='utf-8')
    finally:
        try:
            if owned_buffer:
                console.command('free', r'released_bytes=')
            if original_period is not None:
                console.command(f'sample period {original_period}', rf'period_ms={original_period}')
                if saved:
                    console.command('save', rf'saved_period_ms={original_period}')
                console.command('sample start' if original_running else 'sample stop', r'sampling=')
        finally:
            console.close()
            (out / 'serial_smoke.txt').write_text(''.join(console.transcript), encoding='utf-8')


if __name__ == '__main__':
    main()
