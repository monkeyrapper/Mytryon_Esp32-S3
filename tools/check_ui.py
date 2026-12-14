"""Browser checks with mock data. This does not test board networking."""
import base64
import json
from pathlib import Path
import subprocess
import time
import urllib.request
import websocket

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'validation'
MOCK = r"""
window.qaErrors=[];window.addEventListener('error',e=>qaErrors.push(e.message));
window.qaActions=[];window.confirm=()=>true;
window.qaWifi={state:'idle',ssid:'',saved_ssid:'',ip:'0.0.0.0',connected:false,busy:false,saved:false,current_saved:false,attempts:0,retry_in_ms:0,last_error:0,save_error:0};
window.qaSavedSsid='';window.qaPosted=null;
window.qaReboot=()=>{qaWifi={...qaWifi,state:'connected',ssid:qaSavedSsid,saved_ssid:qaSavedSsid,ip:'192.168.20.64',connected:true,busy:false,saved:true,current_saved:true,last_error:0};qaState.sta_ip=qaWifi.ip};
window.qaState={os:'Zephyr 4.5.0',version:'0.2.2',uptime_ms:123456,samples:5,
running:true,period_ms:1000,stack_unused_bytes:3000,held_bytes:0,threads:16,queued:0,
internal:{total:98304,free:60000,max_used:40000},psram:{total:6291400,free:6200000,max_used:100000},
history_count:5,history_capacity:120,saved_period_ms:1000,ssid:'Z-S3-Monitor-DEMO',sta_ip:'0.0.0.0'};
window.fetch=async(url,o={})=>{let data;
if(url==='/api/status')data={...qaState};
else if(url==='/api/history')data={records:Array.from({length:5},(_,i)=>[i+1,i*1000,60000-i*50,6200000-i*1000])};
else if(url==='/api/history.csv')return new Response('sequence,uptime_ms,system_heap_free,psram_app_heap_free\r\n1,1000,60000,6200000\r\n');
else if(url==='/api/control'){
 if('X-Device-Key' in o.headers)throw Error('Unexpected management key');
 let v=JSON.parse(o.body);qaActions.push(v.action);
 if(v.action==='stop')qaState.running=false;
 if(v.action==='start')qaState.running=true;
 if(v.action==='period')qaState.period_ms=v.value;
 if(v.action==='save')qaState.saved_period_ms=qaState.period_ms;
 if(v.action==='alloc'){qaState.held_bytes=v.value*1024;qaState.psram={...qaState.psram,free:6200000-v.value*1024}}
 if(v.action==='free'){qaState.held_bytes=0;qaState.psram={...qaState.psram,free:6200000}}
 data={ok:true,message:v.action==='test'?'Memory test passed':'Command queued',bytes:v.action==='test'?v.value*1024:0,elapsed_ms:3};
}else if(url==='/api/wifi'){
 if(!o.method)data={...qaWifi};
 else{
  if('X-Device-Key' in o.headers)throw Error('Unexpected management key');
  const v=Object.fromEntries(new URLSearchParams(o.body));qaActions.push('wifi-'+v.action);
  if(v.action==='forget'){qaSavedSsid='';qaWifi={...qaWifi,state:'idle',ssid:'',saved_ssid:'',ip:'0.0.0.0',connected:false,busy:false,saved:false,current_saved:false};}
  else{qaPosted=v;qaWifi={...qaWifi,state:'connecting',ssid:v.ssid,connected:false,busy:true,attempts:1};setTimeout(()=>{if(v.ssid==='Bad Network')qaWifi={...qaWifi,state:'failed',busy:false,last_error:1};else{qaSavedSsid=v.ssid;qaReboot()}},300)}
  data={ok:true,message:'Wi-Fi request queued'};
 }
}else throw Error('Unexpected route '+url);
return new Response(JSON.stringify(data),{headers:{'Content-Type':'application/json'}})};
"""


class DevTools:
    def __init__(self, url):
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
        result = self.call('Runtime.evaluate', expression=expression, returnByValue=True, awaitPromise=True)
        if 'exceptionDetails' in result:
            raise RuntimeError(result['exceptionDetails'])
        return result['result'].get('value')


def main():
    OUT.mkdir(exist_ok=True)
    profile = OUT / ('chrome_' + str(time.time_ns()))
    html = ROOT / 'web' / 'index.html'
    browser = Path(r'C:\Program Files\Google\Chrome\Application\chrome.exe')
    process = subprocess.Popen([str(browser), '--headless', '--disable-gpu', '--no-first-run',
                               '--no-default-browser-check', '--remote-debugging-port=0',
                               '--user-data-dir=' + str(profile), 'about:blank'],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                              creationflags=subprocess.CREATE_NO_WINDOW)
    client = None
    try:
        port_file = profile / 'DevToolsActivePort'
        deadline = time.monotonic() + 20
        while not port_file.exists():
            if time.monotonic() > deadline:
                raise RuntimeError('Chrome startup timeout')
            time.sleep(0.1)
        port = port_file.read_text().splitlines()[0]
        with urllib.request.urlopen(f'http://127.0.0.1:{port}/json/list') as response:
            target = next(t for t in json.load(response) if t['type'] == 'page')
        client = DevTools(target['webSocketDebuggerUrl'])
        client.call('Page.enable')
        client.call('Page.addScriptToEvaluateOnNewDocument', source=MOCK)
        for label, width, height in [('desktop', 1280, 1500), ('mobile', 390, 3100)]:
            client.call('Emulation.setDeviceMetricsOverride', width=width, height=height,
                        deviceScaleFactor=1, mobile=label == 'mobile')
            client.call('Page.navigate', url=html.as_uri())
            deadline = time.monotonic() + 10
            while client.evaluate("document.getElementById('connection')?.textContent") != '设备在线':
                if time.monotonic() > deadline:
                    raise RuntimeError('Page failed to load')
                time.sleep(0.1)
            checks = client.evaluate(r"""(async()=>{
const check=(v,m)=>{if(!v)throw Error(m)},click=a=>document.querySelector('[data-action="'+a+'"]').click();
const wait=()=>new Promise(r=>setTimeout(r,100));
check(!document.getElementById('key'),'management key UI removed');
check(buttons.every(b=>!b.disabled),'controls without key');
click('stop');await wait();check(latest.running===false,'stop');
$('period').value='200';click('period');await wait();check(latest.period_ms===200,'period');
click('save');await wait();check(latest.saved_period_ms===200,'save');
click('start');await wait();check(latest.running,'start');
click('alloc');await wait();check(latest.held_bytes===262144,'alloc');
click('free');await wait();check(latest.held_bytes===0,'free');
click('test');await wait();check($('control-message').textContent.includes('自检通过'),'test');
$('wifi-ssid').value='Lab " & +';$('wifi-password').value='pa"\\&+%ss';
$('wifi-form').dispatchEvent(new Event('submit',{cancelable:true}));await wait();
check(qaPosted.ssid==='Lab " & +'&&qaPosted.password==='pa"\\&+%ss','encoded credentials');
check($('wifi-password').value==='','password cleared after submit');
await new Promise(r=>setTimeout(r,400));await poll();
check(wifiLatest.connected&&wifiLatest.current_saved,'connection saved state');
check($('wifi-url').href==='http://192.168.20.64/','LAN URL');
qaReboot();await poll();check($('wifi-saved').textContent.includes(qaSavedSsid),'saved config after simulated reboot');
$('wifi-ssid').value='Bad Network';$('wifi-password').value='12345678';
$('wifi-form').dispatchEvent(new Event('submit',{cancelable:true}));await new Promise(r=>setTimeout(r,500));await poll();
check(wifiLatest.state==='failed'&&wifiLatest.saved_ssid!=='Bad Network','failed candidate keeps saved network');
$('wifi-forget').click();await wait();await poll();check(!wifiLatest.saved&&wifiLatest.state==='idle','forget');
let count=qaActions.length;$('wifi-ssid').value='x';$('wifi-password').value='short';
$('wifi-form').dispatchEvent(new Event('submit',{cancelable:true}));await wait();check(qaActions.length===count,'short password rejected');
$('wifi-security').value='open';$('wifi-security').dispatchEvent(new Event('change'));
check($('wifi-password').disabled,'open network input');
$('wifi-form').dispatchEvent(new Event('submit',{cancelable:true}));await wait();check(qaPosted.password===''&&qaPosted.security==='open','open network');
await new Promise(r=>setTimeout(r,400));await poll();
check(points.length===5,'board history');
check(document.documentElement.scrollWidth<=window.innerWidth+1,'horizontal overflow');
check(qaErrors.length===0,'JavaScript errors');
return {passed:true,actions:qaActions,width:innerWidth,errors:qaErrors};})()""")
            capture = client.call('Page.captureScreenshot', format='png', captureBeyondViewport=False)
            (OUT / f'ui_{label}.png').write_bytes(base64.b64decode(capture['data']))
            print(label, json.dumps(checks))
    finally:
        if client:
            client.socket.close()
        process.terminate()
        process.wait(timeout=10)


if __name__ == '__main__':
    main()
