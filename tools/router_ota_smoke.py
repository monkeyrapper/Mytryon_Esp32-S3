"""Hardware HTTP/OTA checks through USB. --ota performs two uploads and reboots.

Close monitor first. netcheck writes the spare application slot; --ota additionally
tests rollback by resetting an unconfirmed boot, then confirms a normal upgrade.
Router passwords and management keys are never written into the report.
"""
import argparse
import json
from pathlib import Path
import re
import time

import serial
from serial_smoke import Console, ANSI


def boot_ready(console, timeout=30):
    """Return immediately at READY so reset can precede OTA confirmation."""
    data = b''
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            data += console.serial.read(512)
        except serial.SerialException:
            console.serial.close()
            time.sleep(0.3)
            try:
                console.open()
            except serial.SerialException:
                continue
        clean = ANSI.sub('', data.decode('utf-8', errors='replace')).replace('\r', '')
        if re.search(r'READY period_ms=\d+', clean):
            console.transcript.append(clean)
            return clean
    raise RuntimeError('No READY after OTA restart')


def state(console):
    info = console.command('info', r'ota_capacity=\d+')
    match = re.search(r'firmware=(\S+) partition=(\S+) ota_state=(\S+) ota_capacity=(\d+)', info)
    assert match, info
    return dict(zip(('version', 'partition', 'state', 'capacity'), match.groups()))


def private_key(console):
    text = console.command('key', r'DEVICE_KEY=[0-9a-f]{32}')
    key = re.search(r'DEVICE_KEY=([0-9a-f]{32})', text).group(1)
    console.transcript[-1] = re.sub(r'DEVICE_KEY=[0-9a-f]{32}', 'DEVICE_KEY=[redacted]', console.transcript[-1])
    return key


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--port', default='COM19')
    parser.add_argument('--ota', action='store_true')
    args = parser.parse_args()
    out = Path(__file__).resolve().parents[1] / 'build' / 'validation'
    out.mkdir(parents=True, exist_ok=True)
    console = Console(args.port)
    checks = []
    report = {'port': args.port, 'checks': checks}
    try:
        console.command('', r's3>')
        before = state(console)
        expected_version = (Path(__file__).resolve().parents[1] / 'version.txt').read_text(encoding='utf-8').strip()
        assert before['capacity'] == '4194304' and before['version'] == expected_version, before
        initial_sample = console.command('sample status', r'period_ms=\d+')
        original_period = int(re.search(r'period_ms=(\d+)', initial_sample).group(1))
        original_key = private_key(console)
        console.command('netcheck', r'NETWORK CHECK PASS', timeout=90)
        checks.append('real HTTP authentication, invalid form and OTA header, interrupted upload, corrupt image, unchanged boot selection')
        checks.append('router form decoding and NVS save/forget when unprovisioned; existing credentials preserved')
        print('PASS HTTP auth, router settings and OTA failure paths', flush=True)
        if args.ota:
            console.command('otacheck', r'OTA UPLOAD PASS', timeout=90)
            boot_ready(console)
            # Intentionally reset during PENDING_VERIFY, before the 2-second self-check.
            console.serial.write(b'reboot\r')
            console.serial.flush()
            boot_ready(console)
            rolled_back = state(console)
            assert rolled_back['partition'] == before['partition'], (before, rolled_back)
            assert rolled_back['state'] == 'valid', rolled_back
            checks.append('actual bootloader rollback after reset before first-boot confirmation')
            print('PASS actual rollback to ' + rolled_back['partition'], flush=True)
            console.command('otacheck', r'OTA UPLOAD PASS', timeout=90)
            boot_ready(console)
            # The console and HTTP server must be up before confirmation can pass.
            console.capture(r'OTA_CONFIRMED:', timeout=30)
            after = state(console)
            assert after['partition'] != before['partition'] and after['state'] == 'valid', after
            assert private_key(console) == original_key, 'Management key changed across OTA'
            console.command('webcheck', r'HTTP CHECK PASS', timeout=30)
            console.command('sample status', rf'sampling=running period_ms={original_period}')
            checks.append('real HTTP streaming of running image, spare-slot boot and startup HTTP/PSRAM confirmation')
            checks.append('management key and saved sampling period preserved across OTA')
            report['before'] = before
            report['after'] = after
            print('PASS OTA ' + before['partition'] + ' -> ' + after['partition'] + ', startup confirmed; key and period preserved', flush=True)
        report['passed'] = True
        (out / 'router_ota_checks.json').write_text(json.dumps(report, indent=2), encoding='utf-8')
    finally:
        console.close()
        (out / 'router_ota_serial.txt').write_text(''.join(console.transcript), encoding='utf-8')


if __name__ == '__main__':
    main()
