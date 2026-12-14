"""Upgrade over the LAN and check the actual recorder. Close monitor first.

The key is obtained from USB, held only in RAM, and never included in reports.
The test resets the board, briefly disconnects its station, changes runtime
sampling/alarms, and restores the original runtime sampling configuration.
"""
import argparse
import csv
import http.client
import io
import json
from pathlib import Path
import re
import statistics
import threading
import time
from urllib.parse import urlsplit

from serial_smoke import Console


class Device:
    def __init__(self, url, port):
        self.url = url.rstrip('/')
        self.port = port
        self.host = urlsplit(url).netloc
        self.connection = None
        c = Console(port)
        try:
            c.serial.write(b'\x15\r')
            c.capture(r's3>')
            text = c.command('key', r'DEVICE_KEY=[a-f0-9]{32}')
            self.key = re.search(r'DEVICE_KEY=([a-f0-9]{32})', text).group(1)
            c.transcript.clear()
        finally:
            c.close()

    def close(self):
        if self.connection:
            self.connection.close()
            self.connection = None

    def request(self, path, method='GET', body=None, content_type=None):
        if path == '/api/ota':
            self.close()
            self.connection = http.client.HTTPConnection(self.host, timeout=180)
        if self.connection is None:
            self.connection = http.client.HTTPConnection(self.host, timeout=35)
        headers = {'X-Device-Key': self.key}
        if content_type:
            headers['Content-Type'] = content_type
        try:
            self.connection.request(method, path, body=body, headers=headers)
            response = self.connection.getresponse()
            data = response.read()
            return response.status, data
        except Exception:
            self.close()
            raise

    def status(self):
        code, data = self.request('/api/status')
        assert code == 200, (code, data[:200])
        return json.loads(data)

    def get(self, path):
        code, data = self.request(path)
        assert code == 200, (code, data[:200])
        return json.loads(data)

    def control(self, action, value=None):
        path = '/api/control?action=' + action
        if value is not None:
            path += '&value=' + str(value)
        code, data = self.request(path, 'POST', b'')
        assert code == 200 and json.loads(data)['ok'], (code, data[:200])
        return json.loads(data)

    def usb(self, command, expected, timeout=15):
        c = Console(self.port)
        try:
            c.serial.write(b'\x15\r')
            c.capture(r's3>')
            return c.command(command, expected, timeout)
        finally:
            c.close()

    def until(self, predicate, timeout=30):
        deadline = time.monotonic() + timeout
        last = None
        while time.monotonic() < deadline:
            try:
                last = self.status()
                if predicate(last):
                    return last
            except (OSError, http.client.HTTPException):
                self.close()
            time.sleep(.2)
        raise RuntimeError('Device condition timed out: ' + str(last and last.get('history')))


def history_snapshot(device):
    rows = []
    after = through = 0
    boot = None
    while True:
        data = device.get(f'/api/history?after={after}&through={through}&limit=64')
        assert not data['cursor_lost'], data
        if boot is None:
            boot, through = data['boot_id'], data['snapshot_end']
        assert data['boot_id'] == boot
        rows.extend(data['records'])
        if not data['records'] or data['next_after'] >= through:
            break
        assert data['next_after'] > after
        after = data['next_after']
    assert all(a['seq'] < b['seq'] and a['uptime_ms'] <= b['uptime_ms'] for a, b in zip(rows, rows[1:]))
    return rows, boot


def check_allocation_failure(device, output):
    """Keep ample PSRAM free while deliberately requesting a second 4 MiB block."""
    before = device.status()
    assert before['held_bytes'] == 0, 'Release the existing experimental buffer first'
    owned = False
    try:
        device.control('period', 100)
        device.control('start')
        device.control('alloc', 4096)
        owned = True
        held = device.until(lambda s: s['held_bytes'] == 4194304)
        assert held['psram']['free'] > 1024 * 1024
        time.sleep(.35)
        code, data = device.request('/api/control?action=test&value=4096', 'POST', b'')
        assert code == 503 and json.loads(data)['message'] == 'ESP_ERR_NO_MEM'
        failed = device.until(lambda s: s['history']['allocation_failures'] > before['history']['allocation_failures'])
        assert failed['held_bytes'] == 4194304, 'Failed temporary allocation changed the owned buffer'
        events = device.get('/api/events')['events']
        assert any(e['name']=='allocation_failed' and e['value']==4194304 for e in events)
        device.control('free')
        owned = False
        recovered = device.until(lambda s: s['held_bytes']==0 and s['psram']['free'] >= before['psram']['free']-16384)
        time.sleep(.35)
        result = {'passed':True,'held_bytes':4194304,'free_while_held':held['psram']['free'],
            'before_free':before['psram']['free'],'recovered_free':recovered['psram']['free'],
            'allocation_failures_before':before['history']['allocation_failures'],
            'allocation_failures_after':failed['history']['allocation_failures']}
        output.write_text(json.dumps(result,indent=2),encoding='utf-8')
        print('PASS actual allocation failure event, original buffer ownership and PSRAM recovery',flush=True)
        return result
    finally:
        if owned:
            device.control('free')
        device.control('period',before['period_ms'])
        device.control('start' if before['running'] else 'stop')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--url', default='http://192.168.20.64')
    parser.add_argument('--port', default='COM19')
    parser.add_argument('--upgrade', type=Path)
    parser.add_argument('--seconds', type=int, default=420)
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    out = root / 'build/validation'
    out.mkdir(parents=True, exist_ok=True)
    device = Device(args.url, args.port)
    report = {'url': args.url, 'checks': [], 'passed': False}
    measurements = []
    original = device.status()
    original_config = (original['period_ms'], original['running'])
    try:
        if args.upgrade:
            image = args.upgrade.read_bytes()
            assert image[48:80].split(b'\0', 1)[0] == b'3.0.0'
            # Keep the USB receiver draining while diagnosing an update. It also
            # preserves the board-side reason if the radio transfer fails.
            monitor = Console(args.port)
            serial_log = []
            stopped = threading.Event()
            def read_serial():
                while not stopped.is_set():
                    try:
                        chunk = monitor.serial.read(1024)
                        if chunk:
                            serial_log.append(chunk)
                    except Exception:
                        return
            reader = threading.Thread(target=read_serial, daemon=True)
            reader.start()
            upload_started = time.monotonic()
            try:
                code, data = device.request('/api/ota', 'POST', image, 'application/octet-stream')
            finally:
                stopped.set();reader.join(timeout=2);monitor.close()
                log = b''.join(serial_log).decode('utf-8', errors='replace')
                log = re.sub(r'DEVICE_KEY=[a-f0-9]{32}', 'DEVICE_KEY=[redacted]', log)
                (out/'history_ota_upload_serial.txt').write_text(log,encoding='utf-8')
                print('LAN upload elapsed '+str(round(time.monotonic()-upload_started,2))+'s',flush=True)
            assert code == 200 and json.loads(data)['ok'], (code, data[:200])
            device.close()
            after = device.until(lambda s: s['firmware']['version'] == '3.0.0' and s['firmware']['state'] == 'valid', 45)
            assert after['firmware']['partition'] != original['firmware']['partition']
            report['before_firmware'] = original['firmware']
            report['after_firmware'] = after['firmware']
            report['checks'].append('actual LAN OTA to 3.0.0, spare-slot boot, startup HTTP/PSRAM confirmation and router reconnect')
            print('PASS wireless OTA to 3.0.0, startup confirmed, router reconnected', flush=True)
        status = device.status()
        assert status['history']['capacity'] == 3600 and status['history']['bytes'] == 115200
        check_allocation_failure(device,out/'history_allocation_failure.json')
        device.control('period', 100)
        device.control('start')
        device.until(lambda s: s['history']['count'] >= 12)
        diagnostic = device.usb('history check', r'HISTORY QUEUE PASS')
        assert 'synthetic_records=0' in diagnostic
        device.until(lambda s: s['history']['probe_dropped'] >= 3)
        report['checks'].append('real 32-message queue saturation: nonblocking rejection and separate probe-drop count, no synthetic samples')
        device.control('alarm', 512)
        device.until(lambda s: s['history']['internal_low'])
        time.sleep(.5)
        events = device.get('/api/events')['events']
        assert sum(e['name'] == 'internal_low' for e in events) == 1
        device.control('alarm', 64)
        device.until(lambda s: not s['history']['internal_low'])
        events = device.get('/api/events')['events']
        assert any(e['name'] == 'internal_recovered' for e in events)
        code, _ = device.request('/api/control?action=alarm&value=0', 'POST', b'')
        assert code == 400 and device.status()['history']['internal_threshold'] == 65536
        for path in ['/api/history?limit=0', '/api/history?limit=65', '/api/history?after=-1', '/api/history?after=18446744073709551616']:
            code, _ = device.request(path)
            assert code == 400, path
        report['checks'].append('real low-memory alarm and recovery with hysteresis, deduplication, rejected threshold and cursor boundaries')
        before_disconnect = device.status()
        device.close()
        device.usb('net reconnect', r'Router reconnect requested')
        recovered = device.until(lambda s: s['router']['connected'] and s['history']['wifi_disconnects'] > before_disconnect['history']['wifi_disconnects'], 35)
        assert recovered['history']['boot_id'] == before_disconnect['history']['boot_id']
        assert recovered['history']['count'] >= before_disconnect['history']['count']
        report['checks'].append('actual station disconnect/reconnect recorded; board history survives network interruption')
        print('PASS queue saturation, alarms, input boundaries and actual Wi-Fi reconnect', flush=True)
        old_boot = recovered['history']['boot_id']
        device.close()
        device.usb('reboot', r'Rebooting')
        fresh = device.until(lambda s: s['history']['boot_id'] != old_boot and s['router']['connected'], 35)
        assert fresh['history']['count'] < recovered['history']['count']
        assert fresh['history']['probe_dropped'] == 0
        report['reboot_loaded_period_ms'] = fresh['period_ms']
        report['checks'].append('reboot clears volatile history/events/counters and retains saved router, key and period')
        device.control('period', 100)
        device.control('start')
        started = last_progress = time.monotonic()
        baseline_boot = fresh['history']['boot_id']
        pagination_checked = False
        while time.monotonic() - started < args.seconds:
            s = device.status()
            h = s['history']
            assert h['boot_id'] == baseline_boot, 'Unexpected reboot during soak'
            assert h['count'] <= 3600 and h['dropped_samples'] == 0 and h['dropped_events'] == 0
            assert h['logger_stack_min'] > 512
            measurements.append({'elapsed_s':round(time.monotonic()-started,2),'samples':s['samples'],
                'history':h,'internal':s['internal'],'psram':s['psram']})
            if not pagination_checked and h['count'] >= 150:
                rows, boot = history_snapshot(device)
                assert len(rows) >= 150 and boot == baseline_boot
                first_seq = rows[0]['seq']
                # New connections model separate browsers/refresh, with no client cache.
                device.close()
                second, boot2 = history_snapshot(device)
                assert boot2 == boot and second[0]['seq'] == first_seq
                pagination_checked = True
                report['checks'].append('multi-page history snapshot and independent reload retain device records')
            if time.monotonic() - last_progress >= 30:
                code, data = device.request('/api/history.csv')
                assert code == 200
                csv_rows = list(csv.DictReader(io.StringIO(data.decode('utf-8'))))
                assert len(csv_rows) <= 3600
                assert all(int(a['sequence']) < int(b['sequence']) for a,b in zip(csv_rows,csv_rows[1:]))
                (out/'history_export.csv').write_bytes(data)
                print(f"SOAK {int(time.monotonic()-started)}s: retained={h['count']} overwritten={h['overwritten']} dropped=0 internal={s['internal']['free']} psram={s['psram']['free']}",flush=True)
                last_progress = time.monotonic()
            time.sleep(2)
        final = device.status()
        rows, boot = history_snapshot(device)
        assert final['history']['count'] == 3600 and final['history']['overwritten'] > 0
        assert len(rows) == 3600 and boot == baseline_boot
        assert rows[-1]['seq']-rows[0]['seq'] == 3599
        code, stale = device.request('/api/history?after=1&limit=1')
        assert code == 200 and json.loads(stale)['cursor_lost']
        report['checks'].append('3600 actual 100-ms samples retained, physical wrap overwrites oldest, chronological pages and stale-cursor detection')
        warmed = [m for m in measurements if m['elapsed_s'] >= 20]
        assert len(warmed) >= 30
        window = min(20, len(warmed)//2)
        ram_loss = statistics.median(m['internal']['free'] for m in warmed[:window])-statistics.median(m['internal']['free'] for m in warmed[-window:])
        psram_loss = statistics.median(m['psram']['free'] for m in warmed[:window])-statistics.median(m['psram']['free'] for m in warmed[-window:])
        assert ram_loss < 8192 and psram_loss < 16384, (ram_loss,psram_loss)
        report['checks'].append('repeated CSV snapshots during recording and bounded heap during real-time soak')
        report.update(passed=True,elapsed_s=round(time.monotonic()-started,2),final_history=final['history'],
                      first_last_median_internal_loss=ram_loss,first_last_median_psram_loss=psram_loss,
                      firmware=final['firmware'],ring_oldest=rows[0],ring_newest=rows[-1])
        print(f'PASS real recorder wrap and {report["elapsed_s"]}s soak; RAM median loss={ram_loss}, PSRAM median loss={psram_loss}',flush=True)
    finally:
        try:
            if 'history' in device.status():
                device.control('alarm',64)
            device.control('period',original_config[0])
            device.control('start' if original_config[1] else 'stop')
        finally:
            device.close()
            (out/'history_hardware_checks.json').write_text(json.dumps(report,indent=2),encoding='utf-8')
            (out/'history_soak.json').write_text(json.dumps(measurements,indent=2),encoding='utf-8')


if __name__ == '__main__':
    main()
