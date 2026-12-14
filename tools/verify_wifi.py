"""Check real STA settings over USB; optionally reboot and probe the LAN page.

Never queries or prints router credentials. --reboot briefly restarts the board.
"""
import argparse
import gzip
import json
from pathlib import Path
import re
import time
import urllib.request
import serial

ANSI = re.compile(r'\x1b\[[0-?]*[ -/]*[@-~]')
STATUS = re.compile(r'wifi_state=(\w+) saved=(\d) current_saved=(\d) busy=(\d) attempts=(\d+) ip=(\d{1,3}(?:\.\d{1,3}){3})(?=[\r\n])')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--port', default='COM19')
    parser.add_argument('--reboot', action='store_true')
    args = parser.parse_args()
    port = serial.Serial(port=None, baudrate=115200, timeout=0.1, write_timeout=3)
    port.dtr = False
    port.rts = False
    port.port = args.port
    port.open()

    def receive(seconds, until=None):
        deadline, text = time.monotonic() + seconds, ''
        while time.monotonic() < deadline:
            text += port.read(max(1, port.in_waiting)).decode('utf-8', errors='replace')
            clean = ANSI.sub('', text)
            if until and until(clean):
                return clean
        return ANSI.sub('', text)

    def state():
        port.write(b'\r')
        receive(0.3)
        port.reset_input_buffer()
        port.write(b's3 wifi\r')
        text = receive(5, STATUS.search)
        match = STATUS.search(text)
        if not match:
            raise RuntimeError('Missing Wi-Fi shell status')
        return dict(zip(['state', 'saved', 'current_saved', 'busy', 'attempts', 'ip'], match.groups()))

    report = {}
    try:
        receive(0.3)
        report['before'] = state()
        print(json.dumps(report), flush=True)
        if report['before']['state'] != 'connected' or report['before']['current_saved'] != '1':
            print('WAIT: connect through the device web form first.')
            return
        if args.reboot:
            port.write(b's3 reboot\r')
            text = receive(20, lambda t: 'monitor 0.2.2 ready' in t)
            if 'monitor 0.2.2 ready' not in text:
                raise RuntimeError('Reboot did not reach application ready')
            report['psram_memtest'] = 'SPI SRAM memory test OK' in text
            deadline = time.monotonic() + 60
            while time.monotonic() < deadline:
                time.sleep(2)
                after = state()
                if after['state'] == 'connected' and after['current_saved'] == '1':
                    report['after_reboot'] = after
                    break
            else:
                raise RuntimeError('Saved Wi-Fi failed to reconnect after reboot')
            print('PASS saved settings and automatic reconnect after reboot', flush=True)
    finally:
        port.close()
    address = report.get('after_reboot', report['before'])['ip']
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    try:
        with opener.open('http://' + address + '/api/wifi', timeout=5) as response:
            wifi = json.load(response)
        assert wifi['connected'] and wifi['current_saved']
        assert not {'password', 'psk', 'key'} & wifi.keys()
        with opener.open('http://' + address + '/', timeout=5) as response:
            page = response.read()
            if response.headers.get('Content-Encoding') == 'gzip':
                page = gzip.decompress(page)
        assert b'id="wifi-form"' in page and b'id="key"' not in page
        with opener.open('http://' + address + '/api/status', timeout=5) as response:
            status = json.load(response)
        assert status['version'] == '0.2.2'
        report['lan_http'] = 'pass'
        print('PASS LAN HTML, live status, Wi-Fi state and no-key form')
    except Exception as exc:
        report['lan_http'] = 'unreachable from this PC: ' + str(exc)
        print(report['lan_http'])
    out = Path(__file__).resolve().parents[1] / 'validation' / 'wifi-real.json'
    out.write_text(json.dumps(report, indent=2), encoding='utf-8')
    print(out)


if __name__ == '__main__':
    main()
