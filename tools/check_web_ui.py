"""Offline UI checks using generated mock responses, not a hardware test."""

import argparse
import base64
import json
from pathlib import Path
import subprocess
import sys
import time
import urllib.request


MOCK = r"""
<script>
window.qaErrors=[];window.addEventListener('error',e=>qaErrors.push(e.message));
window.mockOffline=false;
window.mockState={chip:'esp32s3',idf:'v6.1.1',uptime_ms:123456,flash_bytes:16777216,
psram_bytes:8388608,ssid:'S3-Monitor-DEMO',clients:1,tasks:12,running:true,period_ms:1000,
samples:12,sampled_at_ms:123000,sample_cpu:1,stack_min_bytes:3012,held_bytes:0,
internal:{total:360448,free:245760,largest:180224,minimum:235520},
psram:{total:8388608,free:8323072,largest:8257536,minimum:8323072},
sample_internal_free:245760,sample_psram_free:8323072,
router:{configured:false,connected:false,ssid:'',ip:'',state:'not_configured',rssi:0,reason:0,retries:0},
firmware:{version:'3.0.0',partition:'ota_0',state:'valid',capacity:4194304},
history:{boot_id:'abc12345',count:12,capacity:3600,bytes:115200,oldest_seq:1,newest_seq:12,overwritten:0,recorded:12,dropped_samples:0,dropped_events:0,probe_dropped:0,queue_depth:0,queue_peak:2,queue_capacity:32,logger_stack_min:3200,events_total:2,wifi_disconnects:0,allocation_failures:0,internal_threshold:65536,internal_low:false,psram_low:false}};
window.mockRecords=Array.from({length:12},(_,i)=>({seq:i+1,uptime_ms:(i+1)*1000,internal_free:245760-i*64,psram_free:8323072,internal_largest:180224,stack_min_bytes:3012}));
window.mockEvents=[{seq:1,uptime_ms:1,name:'boot',code:1,value:3600},{seq:2,uptime_ms:500,name:'wifi_connected',code:2,value:-48}];
window.qaHistoryRequests=0;
const originalAnchorClick=HTMLAnchorElement.prototype.click;
HTMLAnchorElement.prototype.click=function(){if(this.download){window.qaDownload=this.download;return;}return originalAnchorClick.call(this);};
window.fetch=async function(url,options){
 if(mockOffline)throw new Error('offline');
 const u=new URL(url,'http://192.168.4.1');let result;
 if(u.pathname==='/api/status')result=structuredClone(mockState);
 else if(u.pathname==='/api/history'){
 qaHistoryRequests++;const after=Number(u.searchParams.get('after')||0),through=Number(u.searchParams.get('through'))||mockState.history.newest_seq,limit=Number(u.searchParams.get('limit')||64);
 const records=mockRecords.filter(r=>r.seq>after&&r.seq<=through).slice(0,limit);
 result={ok:true,boot_id:mockState.history.boot_id,capacity:3600,total:mockRecords.length,oldest_seq:mockRecords[0]?.seq||0,newest_seq:mockState.history.newest_seq,snapshot_end:through,next_after:records.at(-1)?.seq||after,cursor_lost:Boolean(after&&after<(mockRecords[0]?.seq||1)-1),records:structuredClone(records)};
 }
 else if(u.pathname==='/api/events')result={ok:true,boot_id:mockState.history.boot_id,total:mockState.history.events_total,capacity:64,events:structuredClone(mockEvents)};
 else if(u.pathname==='/api/history.csv')return {ok:true,status:200,blob:async()=>new Blob(['sequence,uptime_ms,internal_free_bytes,psram_free_bytes,internal_largest_bytes,sample_stack_min_bytes\r\n1,1000,245760,8323072,180224,3012\r\n'],{type:'text/csv'})};
 else if(options?.headers?.['X-Device-Key']!=='1'.repeat(32))return {ok:false,status:401,json:async()=>({ok:false,message:'Management key required'})};
 else if(u.pathname==='/api/wifi'){
 const form=options.body;window.qaRouterForm={action:form.get('action'),ssid:form.get('ssid')};
 if(form.get('action')==='forget')mockState.router={configured:false,connected:false,ssid:'',ip:'',state:'not_configured',rssi:0,reason:0,retries:0};
 else mockState.router={configured:true,connected:true,ssid:form.get('ssid'),ip:'192.168.8.123',state:'connected',rssi:-48,reason:0,retries:0};
 result={ok:true,message:'Router settings saved'};
 }
 else{const a=u.searchParams.get('action'),v=Number(u.searchParams.get('value'));
 result={ok:true,message:'Done',bytes:0,elapsed_ms:320};
 if(a==='alloc'){mockState.held_bytes=v*1024;mockState.psram.free-=v*1024;result.bytes=v*1024;}
 else if(a==='free'){result.bytes=mockState.held_bytes;mockState.psram.free+=result.bytes;mockState.held_bytes=0;}
 else if(a==='start'||a==='stop'){mockState.running=a==='start';result.message=a==='start'?'Sampling started':'Sampling paused';}
 else if(a==='period'){mockState.period_ms=v;result.message='Period updated; Save keeps it after restart';}
 else if(a==='save'){window.qaSaved=mockState.period_ms;result.message='Period saved to NVS';}
 else if(a==='test'){result.bytes=v*1024;result.message='PSRAM test passed; temporary buffer released';}
 else if(a==='alarm'){mockState.history.internal_threshold=v*1024;mockState.history.internal_low=v*1024>mockState.internal.free;result.message='Alarm threshold updated';}
 }
 return {ok:true,status:200,json:async()=>result};
};
window.XMLHttpRequest=class{
 constructor(){this.upload={};this.headers={};}
 open(method,url){this.method=method;this.url=url;}
 setRequestHeader(key,value){this.headers[key]=value;}
 send(file){window.qaUpload={url:this.url,headers:this.headers,size:file.size};setTimeout(()=>{
 this.upload.onprogress?.({lengthComputable:true,loaded:file.size,total:file.size});
 this.status=200;this.responseText=JSON.stringify({ok:true});this.onload();
 setTimeout(()=>{mockState.firmware.partition='ota_1';mockState.firmware.state='valid';refresh();},20);
 },20);}
};
</script>
"""

CHECKS = r"""
<script>
(async()=>{
const wait=()=>new Promise(r=>setTimeout(r,60));
function check(condition,message){if(!condition)throw new Error(message);}
await wait();
check(document.getElementById('ssid').textContent==='S3-Monitor-DEMO','initial status');
check(document.getElementById('allocate').disabled,'management key gate');
check(historyRecords.length===12&&historyRecords[0].seq===1,'load board history before authentication');
check(document.getElementById('eventsList').textContent.includes('路由器已连接'),'event rendering');
check(!document.getElementById('exportCsv').disabled,'read-only export without management key');
document.getElementById('exportCsv').click();await wait();check(qaDownload==='s3-history-abc12345.csv','CSV download');
const key=document.getElementById('deviceKey');key.value='0'.repeat(32);key.dispatchEvent(new Event('input'));
document.getElementById('test').click();await wait();check(document.getElementById('event').textContent.includes('密钥不正确'),'authentication feedback');
key.value='1'.repeat(32);key.dispatchEvent(new Event('input'));
document.getElementById('allocate').click();await wait();
check(mockState.held_bytes===262144,'allocation');
check(document.getElementById('allocate').disabled,'allocation button state');
check(!document.getElementById('release').disabled,'release button state');
document.getElementById('release').click();await wait();check(mockState.held_bytes===0,'release');
document.getElementById('kib').value='0';document.getElementById('test').click();await wait();
check(document.getElementById('event').classList.contains('error'),'invalid input');
document.getElementById('kib').value='256';document.getElementById('test').click();await wait();
check(document.getElementById('event').textContent.includes('校验通过'),'test feedback');
const period=document.getElementById('period');period.value='500';period.dispatchEvent(new Event('change'));
document.getElementById('applyPeriod').click();await wait();check(mockState.period_ms===500,'apply period');
document.getElementById('savePeriod').click();await wait();check(window.qaSaved===500,'save period');
document.getElementById('toggleSample').click();await wait();check(!mockState.running,'pause');
document.getElementById('toggleSample').click();await wait();check(mockState.running,'resume');
mockOffline=true;await refresh();check(document.getElementById('connection').classList.contains('offline'),'offline feedback');
check(document.getElementById('test').disabled,'offline controls');mockOffline=false;await refresh();
check(!document.getElementById('connection').classList.contains('offline'),'reconnect');
const alarm=document.getElementById('internalAlarm');alarm.value='512';alarm.dispatchEvent(new Event('change'));document.getElementById('applyAlarm').click();await wait();
check(mockState.history.internal_low&&document.getElementById('alarmState').classList.contains('warning'),'memory alarm');
alarm.value='64';alarm.dispatchEvent(new Event('change'));document.getElementById('applyAlarm').click();await wait();check(!mockState.history.internal_low,'alarm recovery');
mockRecords=Array.from({length:130},(_,i)=>({seq:i+50,uptime_ms:(i+50)*1000,internal_free:240000,psram_free:8323072,internal_largest:180224,stack_min_bytes:3012}));
Object.assign(mockState.history,{oldest_seq:50,newest_seq:179,count:130,overwritten:49});await refresh();
check(historyRecords.length===130&&historyRecords[0].seq===50&&historyRecords.at(-1).seq===179,'lost cursor recovery and pagination');
const beforeReload=qaHistoryRequests;document.getElementById('reloadHistory').click();await wait();check(historyRecords.length===130&&qaHistoryRequests>beforeReload,'reload retained device history');
mockState.history.boot_id='abc23456';mockRecords=mockRecords.slice(0,2).map((r,i)=>({...r,seq:i+1,uptime_ms:(i+1)*1000}));Object.assign(mockState.history,{oldest_seq:1,newest_seq:2,count:2,overwritten:0});await refresh();
check(historyRecords.length===2&&historyCursor===2&&historyBoot==='abc23456','clear stale browser history after device reboot');
check(document.documentElement.scrollWidth<=window.innerWidth+1,'horizontal overflow');
check(window.innerWidth===window.qaExpectedWidth,'incorrect emulated viewport');
document.getElementById('routerSsid').value='家庭 Wi-Fi + \"demo\"';document.getElementById('routerPassword').value='123';
document.getElementById('routerForm').requestSubmit();await wait();
check(document.getElementById('event').classList.contains('error'),'router password validation');
document.getElementById('routerPassword').value='test-password-123';document.getElementById('routerForm').requestSubmit();await wait();
check(qaRouterForm.ssid==='家庭 Wi-Fi + \"demo\"','SSID preservation');
check(mockState.router.connected&&document.getElementById('routerLink').href==='http://192.168.8.123/','router address');
check(document.getElementById('routerPassword').value==='','password cleared');
document.getElementById('forgetRouter').click();await wait();check(!mockState.router.configured,'forget router');
const input=document.getElementById('firmwareFile'),dt=new DataTransfer();dt.items.add(new File([new Uint8Array(64)],'wrong.bin'));input.files=dt.files;input.dispatchEvent(new Event('change'));
document.getElementById('uploadFirmware').click();await wait();check(!window.qaUpload,'invalid OTA file rejected');
const firmware=new DataTransfer();firmware.items.add(new File([new Uint8Array(512)],'sample_project_12_9.bin'));input.files=firmware.files;input.dispatchEvent(new Event('change'));
document.getElementById('uploadFirmware').click();await wait();await wait();
check(qaUpload.url==='/api/ota'&&qaUpload.headers['X-Device-Key']==='1'.repeat(32),'OTA authenticated request');
check(document.getElementById('uploadText').textContent.includes('升级完成'),'OTA confirmation feedback');
check(document.documentElement.scrollWidth<=window.innerWidth+1,'setup horizontal overflow');
check(qaErrors.length===0,'JavaScript error: '+qaErrors.join(','));
const badge=document.createElement('p');badge.id='qa-result';badge.style='padding:12px;text-align:center;color:#687b88;font:12px sans-serif';
badge.textContent='QA PASS · 模拟数据，仅用于界面验证';document.body.appendChild(badge);
})().catch(e=>{document.body.setAttribute('data-qa-error',e.message);});
</script>
"""


class DevTools:
    def __init__(self, url):
        import websocket
        self.socket = websocket.create_connection(url, timeout=15, suppress_origin=True)
        self.sequence = 0

    def call(self, method, **params):
        self.sequence += 1
        self.socket.send(json.dumps({'id': self.sequence, 'method': method, 'params': params}))
        while True:
            reply = json.loads(self.socket.recv())
            if reply.get('id') == self.sequence:
                if 'error' in reply:
                    raise RuntimeError(reply['error'])
                return reply.get('result', {})

    def evaluate(self, expression):
        return self.call('Runtime.evaluate', expression=expression, returnByValue=True)['result'].get('value')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--browser', default=r'C:\Program Files\Google\Chrome\Application\chrome.exe')
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    out = root / 'build' / 'validation'
    out.mkdir(parents=True, exist_ok=True)
    # Optional QA dependency stays in build/, outside the ESP-IDF environment.
    sys.path.insert(0, str(root / 'build' / 'qa_python'))
    html = (root / 'main' / 'web' / 'index.html').read_text(encoding='utf-8')
    html = html.replace('<script>', MOCK + '<script>', 1).replace('</body>', CHECKS + '</body>')
    preview = out / 'ui_preview.html'
    preview.write_text(html, encoding='utf-8')
    profile = out / ('browser_cdp_' + str(time.time_ns()))
    process = subprocess.Popen([
        args.browser, '--headless', '--disable-gpu', '--no-first-run',
        '--no-default-browser-check', '--hide-scrollbars', '--remote-debugging-port=0',
        '--user-data-dir=' + str(profile), 'about:blank',
    ], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, creationflags=subprocess.CREATE_NO_WINDOW)
    client = None
    try:
        deadline = time.monotonic() + 15
        port_file = profile / 'DevToolsActivePort'
        while not port_file.exists():
            if time.monotonic() > deadline:
                raise RuntimeError('Headless browser did not start')
            time.sleep(0.1)
        port = port_file.read_text().splitlines()[0]
        with urllib.request.urlopen(f'http://127.0.0.1:{port}/json/list', timeout=5) as response:
            targets = json.load(response)
        target = next(t for t in targets if t['type'] == 'page')
        client = DevTools(target['webSocketDebuggerUrl'])
        client.call('Page.enable')
        for label, width, height in [('desktop', 1280, 2500), ('mobile', 390, 4600)]:
            client.call('Emulation.setDeviceMetricsOverride', width=width, height=height,
                        deviceScaleFactor=1, mobile=label == 'mobile')
            client.call('Page.addScriptToEvaluateOnNewDocument', source=f'window.qaExpectedWidth={width};')
            client.call('Page.navigate', url=preview.as_uri() + '?layout=' + label)
            deadline = time.monotonic() + 15
            while True:
                state = client.evaluate("document.getElementById('qa-result')?.textContent || document.body?.getAttribute('data-qa-error') || ''")
                if state:
                    if not state.startswith('QA PASS'):
                        raise RuntimeError(label + ': ' + state)
                    break
                if time.monotonic() > deadline:
                    raise RuntimeError(label + ': UI checks did not finish')
                time.sleep(0.1)
            dom = client.evaluate('document.documentElement.outerHTML')
            (out / f'ui_{label}.html').write_text(dom, encoding='utf-8')
            screenshot = out / f'ui_{label}.png'
            capture = client.call('Page.captureScreenshot', format='png', captureBeyondViewport=False)
            screenshot.write_bytes(base64.b64decode(capture['data']))
            print(f'PASS UI {label} {width}px: history paging/reload/reboot, CSV, alarms, events, memory, auth, router, OTA, layout (mock data)')
            print(screenshot)
    finally:
        if client:
            try:
                client.call('Browser.close')
            except Exception:
                pass
            client.socket.close()
        try:
            process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            process.terminate()


if __name__ == '__main__':
    main()
