"""Read USB logs and run the monitor's physical-shell diagnostics. No key query."""
import argparse
from pathlib import Path
import re
import time
import serial

ANSI = re.compile(r'\x1b\[[0-?]*[ -/]*[@-~]')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--port', default='COM19')
    parser.add_argument('--reboot', action='store_true')
    args = parser.parse_args()
    out = Path(__file__).resolve().parents[1] / 'validation'
    out.mkdir(exist_ok=True)
    port = serial.Serial(port=None, baudrate=115200, timeout=0.1, write_timeout=3)
    port.dtr = False
    port.rts = False
    port.port = args.port
    deadline = time.monotonic() + 10
    while True:
        try:
            port.open()
            break
        except serial.SerialException:
            if time.monotonic() > deadline:
                raise
            time.sleep(0.25)
    transcript = []

    def read(seconds, until=None):
        chunks = []
        deadline = time.monotonic() + seconds
        try:
            while time.monotonic() < deadline:
                value = port.read(max(1, port.in_waiting))
                if value:
                    chunks.append(value.decode('utf-8', errors='replace'))
                    text = ANSI.sub('', ''.join(chunks))
                    if until and until in text:
                        break
        finally:
            # Keep the final messages even if USB disappears during a crash.
            text = ANSI.sub('', ''.join(chunks))
            transcript.append(text)
            print(text, end='', flush=True)
        return text

    try:
        read(3)
        port.write(b'\r')
        read(0.5)
        if args.reboot:
            port.write(b's3 reboot\r')
            text = read(15, 'monitor 0.2.2 ready')
            if 'monitor 0.2.2 ready' not in text:
                raise RuntimeError('Application did not become ready after reboot')
            read(1)
        port.write(b's3 status\r')
        text = read(4, 'LAN=http://')
        if 'system_heap_free=' not in text:
            raise RuntimeError('Monitor status missing')
        read(0.3)
        port.write(b's3 webcheck\r')
        text = read(60, ' failed)')
        if 'WEBCHECK PASS' not in text:
            raise RuntimeError('HTTP self-check did not pass')
        read(0.5)
    finally:
        port.close()
        (out / 'serial-check.log').write_text(''.join(transcript), encoding='utf-8')


if __name__ == '__main__':
    main()
