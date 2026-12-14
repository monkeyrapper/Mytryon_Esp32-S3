"""Read-only browser checks against the real board: history reload and CSV."""
import argparse
import base64
import csv
import json
from pathlib import Path
import subprocess
import sys
import time
import urllib.request

from check_web_ui import DevTools


def ready(client):
    deadline = time.monotonic() + 45
    while time.monotonic() < deadline:
        data = client.evaluate("typeof historyRecords!=='undefined'&&historyRecords.length>1&&!historyLoading ? ({count:historyRecords.length,first:historyRecords[0].seq,last:historyRecords.at(-1).seq,boot:historyBoot,version:latest.firmware.version,overflow:document.documentElement.scrollWidth>innerWidth+1}) : null")
        if data:
            return data
        time.sleep(.15)
    raise RuntimeError('Live history did not load')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--url', default='http://192.168.20.64')
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    out = root / 'build/validation'
    sys.path.insert(0, str(root/'build/qa_python'))
    profile = out/('live_browser_'+str(time.time_ns()))
    downloads = out/('live_csv_'+str(time.time_ns()))
    downloads.mkdir(parents=True,exist_ok=True)
    process = subprocess.Popen([r'C:\Program Files\Google\Chrome\Application\chrome.exe',
        '--headless','--disable-gpu','--no-first-run','--no-default-browser-check',
        '--hide-scrollbars','--remote-debugging-port=0','--user-data-dir='+str(profile),'about:blank'],
        stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,creationflags=subprocess.CREATE_NO_WINDOW)
    client = None
    report = []
    try:
        deadline = time.monotonic()+20
        while not (profile/'DevToolsActivePort').exists():
            if time.monotonic()>deadline:
                raise RuntimeError('Browser did not start')
            time.sleep(.1)
        port = (profile/'DevToolsActivePort').read_text().splitlines()[0]
        with urllib.request.urlopen('http://127.0.0.1:'+port+'/json/list',timeout=5) as response:
            target = next(t for t in json.load(response) if t['type']=='page')
        client = DevTools(target['webSocketDebuggerUrl'])
        client.call('Page.enable')
        for label,width in [('desktop',1280),('mobile',390)]:
            layout_downloads=downloads/label
            layout_downloads.mkdir(parents=True,exist_ok=True)
            client.call('Browser.setDownloadBehavior',behavior='allow',downloadPath=str(layout_downloads))
            client.call('Emulation.setDeviceMetricsOverride',width=width,height=1100,deviceScaleFactor=1,mobile=label=='mobile')
            client.call('Page.navigate',url=args.url+'/?live_check='+label)
            before = ready(client)
            assert not before['overflow'] and before['version']=='3.0.0',before
            client.call('Page.reload',ignoreCache=True)
            after = ready(client)
            assert after['boot']==before['boot'] and after['first']==before['first']
            assert after['count']>=before['count']
            assert client.evaluate("document.getElementById('allocate').disabled&&!document.getElementById('exportCsv').disabled")
            client.evaluate("document.getElementById('exportCsv').click()")
            deadline = time.monotonic()+30
            while not client.evaluate("document.getElementById('event').textContent.includes('CSV 已导出')"):
                if time.monotonic()>deadline:
                    raise RuntimeError('Browser CSV export failed')
                time.sleep(.1)
            image = client.call('Page.captureScreenshot',format='png',captureBeyondViewport=False)
            (out/('history_live_'+label+'.png')).write_bytes(base64.b64decode(image['data']))
            box = client.evaluate("(()=>{const r=document.querySelector('.history-panel').getBoundingClientRect();return {x:r.left,y:r.top+scrollY,width:r.width,height:r.height,scale:1};})()")
            image = client.call('Page.captureScreenshot',format='png',captureBeyondViewport=True,clip=box)
            (out/('history_live_'+label+'_events.png')).write_bytes(base64.b64decode(image['data']))
            report.append({'layout':label,'before_reload':before,'after_reload':after,'csv_feedback':True})
            print('PASS live '+label+': real device history retained across page reload, CSV download, layout',flush=True)
        deadline=time.monotonic()+10
        while len(list(downloads.rglob('*.csv')))<2:
            if time.monotonic()>deadline:
                raise RuntimeError('Browser downloads did not finish')
            time.sleep(.1)
        for file in downloads.rglob('*.csv'):
            rows=list(csv.DictReader(file.open(encoding='utf-8',newline='')))
            assert 1<len(rows)<=3600
        (out/'live_history_ui_checks.json').write_text(json.dumps({'passed':True,'checks':report,'downloads':str(downloads)},indent=2),encoding='utf-8')
    finally:
        if client:
            try:client.call('Browser.close')
            except Exception:pass
            client.socket.close()
        try:process.wait(timeout=5)
        except subprocess.TimeoutExpired:process.terminate()


if __name__=='__main__':
    main()
