import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import test from 'node:test';
import {runInNewContext} from 'node:vm';

const html = readFileSync(new URL('../audio_server/src/main/resources/static/index2.html', import.meta.url), 'utf8');

test('speaker control reports a setting that did not take effect and keeps the confirmed state', () => {
  const start = html.indexOf('  function renderDeviceSpeaker(');
  const end = html.indexOf('  function connectWebSocket(', start);
  assert(start >= 0 && end > start);
  const elements = {deviceSpeaker:{}, targetDeviceId:{value:'unit'}, btnDeviceSpeaker:{}, deviceSpeakerStatus:{}};
  const frames = [];
  let sequence = 0;
  const page = {
    demoDevice:'unit', registered:true, speakerBoundDevice:'unit', speakerMuted:true, speakerPending:null,
    document:{getElementById:id=>elements[id]}, crypto:{randomUUID:()=>`test-${++sequence}`},
    setTimeout:()=>1, clearTimeout() {}, ws:{readyState:1}, WebSocket:{OPEN:1}, sendSignaling:m=>frames.push(m),
  };
  runInNewContext(html.slice(start,end),page);

  page.requestDeviceSpeaker(false);
  assert.equal(frames[0].data.muted,false);
  page.handleDeviceSpeaker({from:'unit',data:{request:'old',muted:false}});
  assert.equal(elements.btnDeviceSpeaker.disabled,true);
  page.handleDeviceSpeaker({from:'unit',data:{request:frames[0].data.request,muted:true}});
  assert.equal(elements.deviceSpeakerStatus.textContent,'设备未保存新设置，请重试');
  assert.equal(elements.btnDeviceSpeaker.textContent,'恢复设备声音');
  assert.equal(elements.btnDeviceSpeaker.disabled,false);

  page.requestDeviceSpeaker(false);
  page.handleDeviceSpeaker({from:'unit',data:{request:frames[1].data.request,muted:false}});
  assert.equal(elements.deviceSpeakerStatus.textContent,'设备扬声器已开启');
  assert.equal(elements.btnDeviceSpeaker.textContent,'静音设备扬声器');
});
