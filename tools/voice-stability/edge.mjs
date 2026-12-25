import {createRequire} from 'node:module';
import fs from 'node:fs/promises';
import {existsSync} from 'node:fs';
import assert from 'node:assert/strict';
import {createSocket} from 'node:dgram';
import {dirname, join, resolve} from 'node:path';
import {DeviceReceiveTrend} from './rtp-trend.mjs';
import {MediaRecovery,RECOVERY_WINDOW_MS,deviceReceiveRate,edgeJitterBuffer} from './media-recovery.mjs';
import {bounded,recoverPage} from './browser-health.mjs';
import {writeReport} from './report-file.mjs';
import {waitForBrowserOffer} from './browser-dial.mjs';
import {findCachedOffer,findCrossedStop,findMediaClose,offerOrigin,recordMediaSetupSerial,deviceIdleOutcome} from './edge-call-evidence.mjs';
import {openEdgeUdpTrace} from './edge-udp-trace.mjs';
import {classifyLongCallTermination,unexpectedTransportFailure,firmwareFailure,isTransientRelayLookupFailure,relayPreflightFailure,signalingFailure} from './edge-failure.mjs';
import {MqttDeviceRelay} from './mqtt-device-relay.mjs';
const {chromium,firefox}=createRequire(import.meta.url)('../../build/radar-browser-tools/node_modules/playwright');
const url='https://voice.2811.top/index2.html?device=189833342344184';
const bridge='http://127.0.0.1:18892';
const device='189833342344184';
let steadyMs=Number(process.env.VOICE_TEST_STEADY_MS || 0);
assert(Number.isInteger(steadyMs) && (steadyMs === 0 || steadyMs >= 30000),'Invalid steady-call duration');
const report={started:new Date().toISOString(),minRounds:Number(process.env.VOICE_TEST_ROUNDS||12),targetMinutes:Number(process.env.VOICE_TEST_MINUTES||0),...(steadyMs?{steadyMs}:{}),phase:'starting',rounds:[]};
report.longMediaRecoveryWindowMs=RECOVERY_WINDOW_MS;
const path=process.env.VOICE_TEST_REPORT || 'build/wifi-overnight-20261201/report.json';
const stopFile=process.env.VOICE_TEST_STOP_FILE;
const stopping=()=>Boolean(stopFile&&existsSync(stopFile));
const mqttFallback = process.env.VOICE_TEST_MQTT_DEVICE_FALLBACK==='1' ||
  existsSync('build/voice-stability/mqtt-device-fallback');
const mqttRelay = mqttFallback ? new MqttDeviceRelay('visit-repair.2811.top',device) : null;
let mqttIceResponse = null;
if (mqttRelay) {
  report.mqttTransport = {
    mode:'device-topic-fallback',
    broker:'visit-repair.2811.top:1883',
    reason:'online service publisher unavailable'
  };
}
class MaintenanceStop extends Error {}
const oneLong=process.env.VOICE_TEST_LONG_DIRECTION;
const longDuration=Number(process.env.VOICE_TEST_LONG_MS||1800000);
assert(Number.isInteger(longDuration)&&longDuration>=30000);
const deadline=Date.parse(process.env.VOICE_TEST_END); assert(Number.isFinite(deadline) && deadline>Date.now()); report.scheduledEnd=new Date(deadline).toISOString();
const steadyFirst=process.env.VOICE_TEST_STEADY_FIRST==='1';
const edgeOnly=process.env.VOICE_TEST_EDGE_ONLY==='1';
const onlyCrossed=process.env.VOICE_TEST_ONLY_CROSSED==='1';
const stopOnPanic=process.env.VOICE_TEST_STOP_ON_PANIC==='1';
const transientRelayRetryDelays=[15000,45000];
class TransientRelayRetry extends Error {
 constructor(evidence){super(evidence.reason);this.evidence=evidence;}
}
if (process.env.VOICE_TEST_FIRMWARE) report.firmwareSha256=process.env.VOICE_TEST_FIRMWARE;
report.transientRelayRetryDelaysMs=transientRelayRetryDelays;
const sleep=ms=>new Promise(r=>setTimeout(r,ms));
const evalPage=(c,fn,arg)=>bounded(c.page.evaluate(fn,arg),`${c.name} 页面没有在时限内回应`);
const probeRelay=c=>bounded(c.page.evaluate(async timeoutMs=>{
 const started=Date.now();
 const servers=browserIceServers(await getIceServers());
 const urls=servers.flatMap(server=>Array.isArray(server.urls)?server.urls:[server.urls]);
 const candidates=[],errors=[];
 const peer=new RTCPeerConnection({iceServers:servers,iceTransportPolicy:'relay'});
 try{
  peer.addEventListener('icecandidateerror',event=>errors.push({
   code:event.errorCode,text:event.errorText,url:event.url
  }));
  peer.addEventListener('icecandidate',event=>{
   const candidate=event.candidate;
   if(candidate?.type==='relay'&&isPublicRelayIPv4(candidate.address))candidates.push({
    protocol:candidate.protocol,address:candidate.address,port:candidate.port
   });
  });
  peer.addTransceiver('audio',{direction:'sendrecv'});
  await peer.setLocalDescription(await peer.createOffer());
  while(!candidates.length&&peer.iceGatheringState!=='complete'&&Date.now()-started<timeoutMs){
   await new Promise(resolve=>setTimeout(resolve,100));
  }
  return {durationMs:Date.now()-started,urls,candidates,errors,gatheringState:peer.iceGatheringState};
 }finally{
  peer.close();
 }
},9000),`${c.name} ICE 预检没有在时限内回应`,12000);
let traceSocket, traceUp, tracePort;
if(process.env.VOICE_TEST_TRACE_RTP==='1'){
 traceUp=createSocket('udp4');traceSocket=createSocket('udp4');
 await new Promise((ok,fail)=>{traceUp.once('error',fail);traceUp.connect(3478,'voice.2811.top',ok);});
 await new Promise((ok,fail)=>{traceSocket.once('error',fail);traceSocket.bind(0,'127.0.0.1',ok);});
 tracePort=traceSocket.address().port;
 let endpoint; const counts={}; report.rtpHeaders=counts;
 const log=(wire,dir)=>{
  let data;
  if(wire.length>=4 && (wire[0]&0xc0)===0x40) data=wire.subarray(4,4+wire.readUInt16BE(2));
  if(wire.length>=20 && [0x0016,0x0017].includes(wire.readUInt16BE(0))) for(let i=20;i+4<=wire.length;){
   const n=wire.readUInt16BE(i+2); if(wire.readUInt16BE(i)===0x0013){data=wire.subarray(i+4,i+4+n);break;} i+=4+((n+3)&~3);
  }
  if(data?.length>=12 && (data[0]&0xc0)===0x80){
   const key=`${dir}:pt=${data[1]&0x7f},ssrc=${data.readUInt32BE(8)},h=${data[0].toString(16)}`;
   counts[key]=(counts[key]||0)+1;
  }
 };
 traceSocket.on('message',(data,remote)=>{endpoint??=remote;if(remote.port!==endpoint.port)return;log(data,'tx');traceUp.send(data);});
 traceUp.on('message',data=>{if(!endpoint)return;log(data,'rx');traceSocket.send(data,endpoint.port,endpoint.address);});
}
const logs=async()=>{const res=await fetch(bridge,{signal:AbortSignal.timeout(2500)});assert(res.ok);const data=await res.json(); assert(data.connected,'COM13 unavailable'); return data.lines;};
const mark=async()=>(await logs()).at(-1)||'';
const since=async a=>(await logs()).filter(l=>l>a);
const command=async command=>{
 if(mqttFallback && mqttIceResponse && /\bcmd ring\b/.test(command)){
  await mqttRelay.publish(mqttIceResponse);
  report.mqttTransport.iceResponsesPublished=(report.mqttTransport.iceResponsesPublished??0)+1;
 }
 const r=await fetch(bridge,{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({command}),signal:AbortSignal.timeout(2500)});
 assert(r.ok,'Serial bridge rejected command');
};
const until=async (f, label, ms=12000)=>{for(let end=Date.now()+ms;Date.now()<end;){const v=await f();if(v)return v;await sleep(130);}throw Error(label);};
const edgeUdpTrace=process.env.VOICE_TEST_REPORT && existsSync(join(dirname(dirname(resolve(path))),'edge-udp-trace'))
 ? await openEdgeUdpTrace(path).catch(error=>{report.edgeUdpTrace={status:'error',reason:error.message};return null;}) : null;
if(edgeUdpTrace) report.edgeUdpTrace={status:'capturing'};
const edge=await chromium.launch({headless:true,executablePath:'C:/Program Files (x86)/Microsoft/Edge/Application/msedge.exe',args:['--use-fake-ui-for-media-stream','--use-fake-device-for-media-stream','--no-proxy-server','--mute-audio','--use-file-for-fake-audio-capture='+process.env.VOICE_TEST_SILENT_AUDIO,...(edgeUdpTrace?.args??[])]});
const ff=edgeOnly?edge:await firefox.launch({headless:true,firefoxUserPrefs:{'media.navigator.streams.fake':true,'media.navigator.permission.disabled':true,...(tracePort?{'media.peerconnection.ice.loopback':true}:{})}});
const clients=[];
const directCalls=new Map();
let latestDirectCall=null;
const directCallOrder=direct=>[...directCalls.values()].sort((a,b)=>a.at-b.at);
function finishDirectCall(direct){
 direct.finished=true;
 if(direct.callId)directCalls.delete(direct.callId);
 if(direct.client.mqttDirectCall===direct)direct.client.mqttDirectCall=null;
 if(latestDirectCall===direct)latestDirectCall=[...directCalls.values()].at(-1)??null;
}
if(mqttRelay)mqttRelay.onMessage(message=>{
 if(!['answer','candidate','reject','bye'].includes(message?.type))return;
 const byCall=message.callId?directCalls.get(message.callId):null;
 const byTarget=message.target?clients.find(c=>c.mqttEndpoint===message.target)?.mqttDirectCall:null;
 const established=[...directCalls.values()].find(d=>d.answered||d.connected);
 const direct=byCall??byTarget??(message.type==='answer'?directCallOrder()[0]??latestDirectCall:
  message.type==='candidate'?established??latestDirectCall:latestDirectCall);
 if(!direct?.client?.deliverSignaling){
  report.mqttTransport.unroutedUpstream??={};
  report.mqttTransport.unroutedUpstream[message.type]=
   (report.mqttTransport.unroutedUpstream[message.type]??0)+1;
  return;
 }
 direct.client.deliverSignaling(JSON.stringify(message));
 direct.client.recordIncoming?.(message);
 report.mqttTransport.upstreamMessagesForwarded=
  (report.mqttTransport.upstreamMessagesForwarded??0)+1;
 if(message.type==='answer')direct.answered=true;
 if(message.type==='reject' && message.data==='busy'){
  const primary=byCall??byTarget;
  finishDirectCall(primary??direct);
  if(established){
   for(const pending of directCallOrder().filter(d=>d!==established))finishDirectCall(pending);
  }
  return;
 }
 if(message.type==='bye'||message.type==='reject')finishDirectCall(direct);
});
const state=c=>evalPage(c,()=>({status:document.querySelector('#callStatus').textContent,peer:pc?.connectionState??'none',ice:pc?.iceConnectionState??'none',answer:!document.querySelector('#btnAnswer').disabled,hangup:!document.querySelector('#btnHangup').disabled}));
async function add(browser,name){
 const c={browser,name};
 await openPage(c);
 clients.push(c);
 return c;
}
function queueMqttFallback(c,frame,kind){
 c.mqttFallbackTail=(c.mqttFallbackTail??Promise.resolve())
  .then(()=>mqttRelay.publish(frame))
  .then(()=>{
   if(kind)report.mqttTransport[kind]=(report.mqttTransport[kind]??0)+1;
  })
  .catch(error=>c.errors.push(`MQTT fallback: ${error.message}`));
}
async function openPage(c){
 const {browser,name}=c;
 const context=await browser.newContext();const page=await context.newPage();const history=[],errors=[];
 Object.assign(c,{context,page,history,errors,captureOffer:false,releaseOffer:null,injectBundle:false,injectedBundle:false});
 c.recordIncoming=message=>history.push({
  dir:'in',type:message.type,t:Date.now(),id:message.callId,
  ...(message.type==='reject'?{reason:message.data,answeredBy:message.answeredBy}:{}),
  source:'mqtt-fallback'
 });
 await page.addInitScript(()=>{
  window.__voiceLifecycle=[];
  window.__voiceIceErrors=[];
  window.RTCPeerConnection=new Proxy(window.RTCPeerConnection,{
   construct(target,args,newTarget){
    const peer=Reflect.construct(target,args,newTarget);
    peer.addEventListener('icecandidateerror',event=>{
     window.__voiceIceErrors.push({at:Date.now(),code:event.errorCode,text:event.errorText?.slice(0,160)});
     if(window.__voiceIceErrors.length>32)window.__voiceIceErrors.shift();
    });
    return peer;
   }
  });
  for(const type of ['visibilitychange','freeze','resume','pagehide','pageshow']){
   window.addEventListener(type,()=>window.__voiceLifecycle.push({type,at:Date.now(),visibility:document.visibilityState}),true);
  }
 });
 page.on('crash',()=>errors.push('Edge page crashed'));
 page.on('close',()=>errors.push('Edge page closed'));
 if(mqttFallback || name.endsWith('-B')) await page.routeWebSocket(/\/signaling(?:\?|$)/,route=>{
  const server=route.connectToServer();
  c.deliverSignaling=frame=>route.send(frame);
  server.onMessage(frame=>{
   let message;
   try{message=JSON.parse(frame);}catch{}
   if(mqttFallback && message?.type==='reject' && ['offline','busy'].includes(message.data)){
    const key=message.data==='offline'?'suppressedServiceOfflineRejects':'suppressedServiceBusyRejects';
    report.mqttTransport[key]=(report.mqttTransport[key]??0)+1;
    return;
   }
   if(mqttFallback && message?.type==='ice_response' && Array.isArray(message.iceServers)){
    mqttIceResponse=JSON.stringify(message);
    queueMqttFallback(c,mqttIceResponse,'iceResponsesPublished');
   }
   if(c.injectBundle){
    try{
     const field=typeof message.data==='string'?'data':'sdp';
     if(message.type==='answer'&&typeof message[field]==='string'){
      const sdp=message[field];
      const match=/^a=group:BUNDLE ([^\r\n]+)\r?$/m.exec(sdp);
      if(match){
       message[field]=sdp.replace(match[0],`a=group:BUNDLE ${match[1]} qa-extra${match[0].endsWith('\r')?'\r':''}`);
       c.injectBundle=false;c.injectedBundle=true;
       frame=JSON.stringify(message);
      }
     }
    }catch{}
   }
   route.send(frame);
  });
  route.onMessage(frame=>{
   let type;try{type=JSON.parse(frame).type;}catch{}
   let message;
    try{message=JSON.parse(frame);}catch{}
    if(mqttFallback && message?.target===device && ['reject','bye'].includes(type)){
     const direct=message.callId?directCalls.get(message.callId):c.mqttDirectCall;
     if(direct)finishDirectCall(direct);
    }
    if(mqttFallback && message?.target===device && type==='speaker_control'){
     queueMqttFallback(c,frame);
     return;
    }
    if(mqttFallback && message?.target===device && type==='offer'){
     c.lastOfferAt=Date.now();
     const duplicate=message.callId?directCalls.get(message.callId):null;
     if(duplicate?.client===c)return;
     for(const stale of [...directCalls.values()])if(stale.client===c)finishDirectCall(stale);
     const now=Date.now(), offerWindow=1500;
     const pending=[...directCalls.values()].filter(d=>!d.finished);
     const recent=pending.filter(d=>now-d.at<=offerWindow);
     const winner=recent[0]??{client:c,endpoint:message.from,callId:message.callId,at:now};
     const direct={client:c,endpoint:message.from,callId:message.callId,at:now};
     c.mqttEndpoint=message.from;
     c.mqttDirectCall=direct;
     latestDirectCall=direct;
     if(direct.callId)directCalls.set(direct.callId,direct);
     if(recent.length){
      for(const loser of [winner,...recent.slice(1),direct].filter(d=>d!==winner)){
        const response={
         type:'reject',from:device,target:loser.endpoint,data:'busy',
         callId:loser.callId,timestamp:Math.floor(Date.now()/1000)
        };
        loser.client.deliverSignaling(JSON.stringify(response));
        loser.client.recordIncoming(response);
        report.mqttTransport.localBusyRejects=
         (report.mqttTransport.localBusyRejects??0)+1;
        finishDirectCall(loser);
      }
      return;
     }
     if(pending.length){
      const response={
       type:'reject',from:device,target:message.from,data:'busy',
       callId:message.callId,timestamp:Math.floor(Date.now()/1000)
      };
      c.deliverSignaling(JSON.stringify(response));
      c.recordIncoming(response);
      report.mqttTransport.localBusyRejects=
       (report.mqttTransport.localBusyRejects??0)+1;
      finishDirectCall(direct);
      return;
     }
    }
   if(type==='offer'){
    const origin=offerOrigin(message?.data ?? message?.sdp);
    if(!history.some(event=>event.dir==='out'&&event.type==='offer'&&
        event.id===message?.callId&&event.origin===origin)){
     const event={dir:'out',type,t:Date.now(),id:message?.callId};
     Object.defineProperty(event,'origin',{value:origin});
     history.push(event);
    }
   }
   if(c.captureOffer && type==='offer'){
    // Fresh-relay gathering can replace the first offer with a second one.
    // Keep every offer local until the crossed-call trigger is in place, then
    // release only the latest SDP so the service observes one simultaneous dial.
    c.heldOfferFrames=(c.heldOfferFrames??0)+1;
    c.releaseOffer=async()=>{
     c.captureOffer=false;c.releaseOffer=null;
     if(mqttFallback){
      // Publish to the device before the service can answer the browser offer.
      // Otherwise the service's crossed reject can overtake the browser SDP.
      queueMqttFallback(c,frame);
      await c.mqttFallbackTail;
     }
     server.send(frame);
    };
    return;
   }
   server.send(frame);
    if(mqttFallback && message?.target===device &&
       ['offer','answer','candidate','reject','bye','version_query'].includes(type) &&
       (type!=='reject'||Boolean(message.callId&&directCalls.has(message.callId)))){
     queueMqttFallback(c,frame);
    }
  });
 });
 page.on('pageerror',e=>errors.push(e.message));
 page.on('websocket',socket=>{for(const [event,dir] of [['framereceived','in'],['framesent','out']]) socket.on(event,frame=>{
  try{
   const m=JSON.parse(frame.payload);
   const event={dir,type:m.type,t:Date.now(),id:m.callId,...(m.type==='reject'?{reason:m.data,answeredBy:m.answeredBy}: {})};
   if(mqttFallback && dir==='in'){
    const direct=m.callId?directCalls.get(m.callId):null;
    if(m.type==='answer'&&direct)direct.answered=true;
    if(['bye','timeout'].includes(m.type)||m.type==='reject'&&m.data!=='offline'){
     if(direct)finishDirectCall(direct);
    }
   }
   if(dir==='out'&&m.type==='offer'){
    const origin=offerOrigin(m.data ?? m.sdp);
    if(origin)Object.defineProperty(event,'origin',{value:origin});
   }
   history.push(event);
  }catch{}
 });});
 if(!process.argv.includes('--live')) await page.route('**/index2.html?device=*',async route=>{
  const source=await fs.readFile('audio_server/src/main/resources/static/index2.html','utf8');
  const traced=source.replace(
   '  function browserIceServers(servers) {\n    return servers;\n  }',
   `  function browserIceServers(servers) {
    return servers.map(server => ({
      ...server,
      urls: [server.urls].flat().map(url =>
        /^turn:/i.test(url) ? 'turn:127.0.0.1:${tracePort}?transport=udp' : url),
    }));
  }`);
  await route.fulfill({body:tracePort?traced:source,contentType:'text/html;charset=utf-8'});
 });
 await page.goto(url);await page.waitForFunction(()=>registered&&ws?.readyState===WebSocket.OPEN,{},{timeout:10000});
}
const click=async(c,id,waitEnabled=0)=>{
 const button=c.page.locator('#'+id), giveUp=Date.now()+waitEnabled;
 while(Date.now()<giveUp && !await button.isEnabled().catch(()=>false))await sleep(250);
 await button.click({timeout:2200});
};
async function dial(c, captured=false){
 const offset=c.history.length;
 const started=Date.now();
 c.lastOfferAt=0;
 // A restarted service re-registers the page within a few seconds. Wait for
 // the control so one reconnect does not fail a whole run of scenarios.
 await click(c,'btnCall',10000);
 await waitForBrowserOffer(async()=>(await state(c)).status,
  ()=>captured ? Boolean(c.releaseOffer) : c.lastOfferAt>=started||c.history.slice(offset).some(m=>m.dir==='out'&&m.type==='offer'), until,c.name);
}
async function dialTogether(callers){
 const results=await Promise.allSettled(callers.map(c=>dial(c)));
 const failure=results.find(r=>r.status==='rejected');
 if(failure)throw failure.reason;
}
const incoming=c=>c.history.findLast(e=>e.dir==='in'&&e.type==='offer');
const reject=(c,t,reason)=>c.history.find(e=>e.t>=t&&e.dir==='in'&&e.type==='reject'&&e.reason===reason);
const dtlsOk=/reason=webrtc_connected/;
const audio=/Send A:-?\d+ \[([1-9]\d*):[1-9]\d*\] Recv A:-?\d+ \[([1-9]\d*):[1-9]\d*\]/;
const deviceAnswer=/reason=local_answer/;
const offerCached=/Offer cached, waiting for user/;
const turnChannelEvent=/AGENT:.*(?:send Channel Bind Request|Receive Channel bind response)|WIFI_ICE: TURN (?:ChannelBind|IPv4 channel confirmed|channel renewed|using Send Indication)|USB TURN ChannelBind|USB ICE peer probe|USB TURN using Send Indication/;
const peerStats=c=>evalPage(c,async()=>{
 const peer=pc;
 if(!peer)return {state:'none',ice:'none'};
 const stats=await peer.getStats();
 const transport=[...stats.values()].find(s=>s.type==='transport');
 const pairs=[...stats.values()].filter(s=>s.type==='candidate-pair').map(s=>({
  selected:s.id===transport?.selectedCandidatePairId || s.selected===true,state:s.state,nominated:s.nominated,
  requestsSent:s.requestsSent,responsesReceived:s.responsesReceived,requestsReceived:s.requestsReceived,
  responsesSent:s.responsesSent,localType:stats.get(s.localCandidateId)?.candidateType,
  remoteType:stats.get(s.remoteCandidateId)?.candidateType
 }));
 return {state:peer.connectionState,ice:peer.iceConnectionState,dtls:transport?.dtlsState,
  dtlsRole:transport?.dtlsRole,tx:transport?.packetsSent,rx:transport?.packetsReceived,pairs};
});
async function linked(c,a){
 // The page drops its peer on timeout; sample while the handshake is live.
 const setup={endpoint:c.name,samples:[]};
 (report.current.mediaSetup??=[]).push(setup);
 const started=Date.now();let nextSample=started,serialCursor;
 return until(async()=>{
  const [s,lines]=await Promise.all([state(c),since(a)]);
  serialCursor=recordMediaSetupSerial(setup,lines,serialCursor);
  if(lines.some(l=>/PeerConnectionState: 8|Guru Meditation/.test(l)))throw Error('ESP32 在媒体连接阶段报错');
  if(/超时|失败|占线|未在线|拒接/.test(s.status))throw Error(s.status);
  const now=Date.now(), connected=s.peer==='connected'&&lines.some(l=>dtlsOk.test(l));
  if(s.peer!=='none'&&(connected||now>=nextSample)){
   nextSample=now+1000;
   const stats=await peerStats(c).catch(()=>null);
   if(stats&&stats.state!=='none')setup.samples.push({atMs:now-started,...stats});
  }
  if(connected){
   if(c.mqttDirectCall)c.mqttDirectCall.connected=true;
   return now;
  }
 },'没有在时限内建立双向媒体',17000);
}
// A signaling outage can stop the hangup bye from reaching the device, which
// would leave an otherwise healthy call up and fail the scenario. Confirm the
// teardown on the serial bridge before reporting the hangup as lost.
async function confirmHangup(before){
 try{
  return await until(async()=>findMediaClose(await since(before)),'ESP32未记录媒体关闭',7000);
 }catch(error){
  const started=await mark();
  await command('cmd close').catch(()=>{});
  const line=await until(async()=>findMediaClose(await since(started)),'ESP32未确认挂断',7000).catch(()=>{throw error;});
  (report.hangupSerialRecovery??=[]).push({at:new Date().toISOString(),scenario:report.current?.name,closed:line.slice(0,26)});
  await save();
  return line;
 }
}
async function hold(c,a,connectedAt,whileActive=async()=>{}){
 let sideError;
 const side=whileActive().catch(e=>{sideError=e;});
 await sleep(Math.max(0,connectedAt+3000-Date.now()));
 const p=await state(c);
 if(edgeOnly){
  const rtp=await evalPage(c,async()=>{
   const stats=[...(await pc.getStats()).values()];
   return {rx:stats.some(s=>s.type==='inbound-rtp'&&s.packetsReceived>0),tx:stats.some(s=>s.type==='outbound-rtp'&&s.packetsSent>0)};
  });
  assert(rtp.rx&&rtp.tx,'Edge 未观察到双向 RTP');
 }
 const beforeHangup=await mark();
 const hangupAt=Date.now();
 await click(c,'btnHangup');
 await side;
 assert.equal(p.peer,'connected','未保持到计划挂断');
 assert((await since(a)).some(line=>audio.test(line)),'未观察到双向 RTP 统计');
 const closed=await confirmHangup(beforeHangup);
 if(sideError)throw sideError;
 const rtp=(await since(a)).findLast(line=>audio.test(line));
 return {holdMs:hangupAt-connectedAt,bidirectional:true,rtpEvidence:rtp||null,hangup:true,hangupMs:Date.now()-hangupAt,closed:closed.slice(0,26)};
}
async function steadyCall(c,a){
 if(process.env.VOICE_TEST_DEVICE_CALLS==='1'){
  await command('cmd ring');await until(async()=>(await state(c)).answer,'网页没有收到来电');await click(c,'btnAnswer');
 }else{await dial(c);await answerIncoming(a,c);}
 const started=await linked(c,a), samples=[];
 report.current.samples=samples;
 const deviceMediaSamples=edgeUdpTrace ? [] : null;
 if(deviceMediaSamples) Object.assign(report.current,{mediaStartedAtMs:started,deviceMediaSamples});
 const turnEvents=report.current.turnEvents=[];
 const deviceReceiveTrend=new DeviceReceiveTrend();
 let lastSerial=a, previous, lastRx=0, lastTx=0, lastDevice=0;
 let lastBrowser=0, lastStats=0, highDelay=0, growingDeviceDelay=0, recovery, previousDevice;
 for(;;){
  const elapsed=Date.now()-started;
  const recoveryLeft=recovery ? RECOVERY_WINDOW_MS-(elapsed-recovery.summary.failedAtMs) : null;
  if(recovery && (recoveryLeft<0 || stopping())){
   throw recovery.finish(elapsed,recoveryLeft<0?'window-ended':'stopped');
  }
  if(stopping())throw new MaintenanceStop();
  const [serialRead, browserRead]=await Promise.allSettled([since(lastSerial),evalPage(c,async(trace)=>{
   const pageState={visibility:document.visibilityState,discarded:document.wasDiscarded===true,events:window.__voiceLifecycle?.slice(-10)};
   const peer=pc;
   if(!peer)return {state:'none',...pageState};
   const state=peer.connectionState,ice=peer.iceConnectionState;
   const rows=[...(await peer.getStats()).values()];
   const transport=rows.find(r=>r.type==='transport');
   const pair=rows.find(r=>r.id===transport?.selectedCandidatePairId);
   const local=rows.find(r=>r.id===pair?.localCandidateId),remote=rows.find(r=>r.id===pair?.remoteCandidateId);
   const relayEndpoint=r=>r?.candidateType==='relay'&&r.address&&r.port
    ? {address:r.address,port:r.port,protocol:r.relayProtocol??r.protocol} : undefined;
   const stream=r=>trace&&(r.kind??r.mediaType)==='audio'
    ? {ssrc:r.ssrc,payloadType:rows.find(c=>c.id===r.codecId)?.payloadType} : {};
   return {...pageState,state:pc===peer?state:'replaced',ice,transport:transport?.dtlsState,
    transportCounters: transport&&{rx:transport.packetsReceived,tx:transport.packetsSent,rxBytes:transport.bytesReceived,txBytes:transport.bytesSent},
    path:pair&&{id:pair.id,rx:pair.packetsReceived,tx:pair.packetsSent,rxBytes:pair.bytesReceived,txBytes:pair.bytesSent,
     rtt:pair.currentRoundTripTime,stunResponses:pair.responsesReceived,stunRequests:pair.requestsReceived,
     local:local?.candidateType,remote:remote?.candidateType,
     ...(trace?{localRelay:relayEndpoint(local),remoteRelay:relayEndpoint(remote)}:{})},
    remoteRtcp:rows.filter(r=>r.type==='remote-inbound-rtp').map(r=>({id:r.id,lost:r.packetsLost,jitter:r.jitter,rtt:r.roundTripTime})),
    rx:rows.filter(r=>r.type==='inbound-rtp'&&Number.isFinite(r.packetsReceived)).map(r=>({id:r.id,n:r.packetsReceived,bytes:r.bytesReceived,t:r.timestamp,...stream(r),
     lost:r.packetsLost,discarded:r.packetsDiscarded,jitter:r.jitter,buffer:r.jitterBufferDelay,
     bufferTarget:r.jitterBufferTargetDelay,bufferMinimum:r.jitterBufferMinimumDelay,emitted:r.jitterBufferEmittedCount,
     concealed:r.concealedSamples,accelerated:r.removedSamplesForAcceleration,decelerated:r.insertedSamplesForDeceleration})),
    tx:rows.filter(r=>r.type==='outbound-rtp'&&Number.isFinite(r.packetsSent)).map(r=>({id:r.id,n:r.packetsSent,bytes:r.bytesSent,t:r.timestamp,...stream(r)}))};
  },Boolean(edgeUdpTrace))]);
  const lines=serialRead.status==='fulfilled'?serialRead.value:[];
  if(deviceMediaSamples) deviceMediaSamples.push(...lines.filter(line=>/^\S+ (?:esp> )?I \(\d+\) webrtc: (?:Send A:|USB_RX_DIAG )/.test(line)));
  for(const line of lines)if(turnChannelEvent.test(line)&&turnEvents.length<48)turnEvents.push(line);
  const point=browserRead.status==='fulfilled'?browserRead.value:{error:String(browserRead.reason).split('\n')[0]};
  const lastMedia=lines.findLast(l=>audio.test(l));
  let deviceRxPps;
  for(const line of lines){
   if(!/webrtc: Send A:/.test(line))continue;
   deviceRxPps=deviceReceiveRate(line,previousDevice);
   previousDevice=line;
  }
  const usbRx=lines.findLast(l=>l.includes('USB_RX_DIAG '));
  const cellChanges=lines.filter(l=>l.includes('USB_CELL_DIAG '));
  if(lastMedia)lastDevice=elapsed;
  point.deviceDelayGrowthMs=deviceReceiveTrend.observe(lastMedia);
  growingDeviceDelay=point.deviceDelayGrowthMs>=1000 ? growingDeviceDelay+1 : 0;
  lastSerial=lines.at(-1)||lastSerial;
  if(point.state==='connected')lastBrowser=elapsed;
  if(point.rx?.length&&point.tx?.length){
   lastStats=elapsed;
   const advance=(current,before)=>current.some(r=>{const old=before?.find(x=>x.id===r.id);return r.n>(old?.n??0);});
   if(advance(point.rx,previous?.rx))lastRx=elapsed;
   if(advance(point.tx,previous?.tx))lastTx=elapsed;
   Object.assign(point,edgeJitterBuffer(point.rx,previous?.rx));
   if(previous && elapsed>previous.atMs){
    const matched=point.rx.map(r=>[r,previous.rx.find(o=>o.id===r.id)]).filter(([r,o])=>o&&r.n>=o.n);
    if(matched.length)point.edgeRxPps=1000*matched.reduce((n,[r,o])=>n+r.n-o.n,0)/(elapsed-previous.atMs);
   }
   highDelay=point.browserBufferMs>=1000 ? highDelay+1 : 0;
   point.atMs=elapsed;
   previous=point;
  }
  const terminal=classifyLongCallTermination(lines);
  samples.push({atMs:elapsed,...point,deviceRtp:lastMedia||null,deviceAgeMs:elapsed-lastDevice,
   browserAgeMs:elapsed-lastBrowser,statsAgeMs:elapsed-lastStats,rxAgeMs:elapsed-lastRx,txAgeMs:elapsed-lastTx,
   ...(usbRx?{usbRx}:{}),...(cellChanges.length?{cellChanges}:{}),...(deviceRxPps!==undefined?{deviceRxPps}:{}),
   ...(terminal.firmware?{deviceFailure:terminal.firmware}:{}),...(terminal.peerClosed?{peerFailure:terminal.peerClosed}:{}),
   ...(serialRead.status==='rejected'?{serialError:String(serialRead.reason).split('\n')[0]}:{})});
  if(terminal.firmware){
   await save();
   throw Error('长通话期间 ESP32 硬件或网络故障');
  }
  if(recovery && ['none','closed','failed','replaced'].includes(point.state)){
   await save();
   throw recovery.finish(elapsed,'call-ended');
  }
  if(terminal.peerClosed){
   await save();
   throw Error(unexpectedTransportFailure(point.deviceAgeMs));
  }
  if(!recovery && steadyMs>=1800000 && elapsed-lastBrowser<20000 && elapsed-lastStats<20000 && elapsed-lastDevice<20000){
   const fault = elapsed-lastRx>=20000
    ? ['Edge 接收 RTP 连续 20 秒未增长','edge']
    : elapsed-lastTx>=20000 ? null
    : highDelay>=3 ? ['Edge 接收音频的缓冲延迟连续三次达到 1 秒','edge']
    : growingDeviceDelay>=3 ? ['ESP32 接收的媒体时间连续三次比通话时钟落后 1 秒','device'] : null;
   if(fault){
    recovery=new MediaRecovery(fault[0],elapsed,fault[1]);
    report.current.recovery=recovery.summary;
    console.log(`FAIL detected, observing recovery for ${RECOVERY_WINDOW_MS/1000}s: ${fault[0]}`);
   }
  }
  if(recovery){
   if(recovery.summary.side==='edge')recovery.observe(elapsed,point.edgeRxPps,point.browserBufferMs);
   else recovery.observe(elapsed,deviceRxPps,point.deviceDelayGrowthMs);
   await save();
   const left=RECOVERY_WINDOW_MS-(Date.now()-started-recovery.summary.failedAtMs);
   if(left<=0){
    const exhausted=recovery.finish(Date.now()-started,'window-ended');
    if(!recovery.recovered())throw exhausted;
    // The lag came back to its normal baseline on its own. A burst like this
    // is sampling jitter rather than a media clock drift, so keep the soak
    // running and retain the evidence for review.
    (report.transientMediaRecoveries??=[]).push({at:new Date().toISOString(),
     scenario:report.current?.name,...recovery.summary});
    console.log('RECOVERED, continuing the long call: '+recovery.summary.reason);
    delete report.current.recovery;
    recovery=null;growingDeviceDelay=0;highDelay=0;
    await save();
    continue;
   }
   await sleep(Math.min(2000,left));
   continue;
  }
  await save();
  assert(elapsed-lastBrowser<20000,'Edge 媒体连接连续 20 秒未恢复');
  assert(elapsed-lastStats<20000,'Edge 连续 20 秒没有可用 RTP 统计');
  assert(elapsed-lastDevice<20000,'ESP32 连续 20 秒未记录双向音频');
  assert(elapsed-lastRx<20000,'Edge 接收 RTP 连续 20 秒未增长');
  assert(elapsed-lastTx<20000,'Edge 发送 RTP 连续 20 秒未增长');
  assert(highDelay<3,'Edge 接收音频的缓冲延迟连续三次达到 1 秒');
  assert(growingDeviceDelay<3,'ESP32 接收的媒体时间连续三次比通话时钟落后 1 秒');
  if(elapsed>=steadyMs && point.state==='connected' && point.rx?.length && point.tx?.length && lastRx>0 && lastTx>0 && lastDevice>0)break;
  assert(elapsed<steadyMs+20000,'计划挂断前未取得完整收发证据');
  await sleep(elapsed>=steadyMs?2000:Math.min(5000,steadyMs-elapsed));
 }
 const before=await mark(), end=Date.now();
 await click(c,'btnHangup');
 await confirmHangup(before);
 return {holdMs:end-started,bidirectional:true,hangup:true,hangupMs:Date.now()-end,samples};
}
const waitOffer=async(a,candidates)=>{
 const callers=Array.isArray(candidates)?candidates:[candidates];
 const latest=callers.flatMap(c=>c.history)
  .filter(m=>m.dir==='out'&&m.type==='offer'&&m.origin)
  .sort((left,right)=>right.t-left.t)[0];
 assert(latest?.origin,'拨测未记录本轮来电标识');
 const match={};
 if(report.current)report.current.offerMatch=match;
 const line=await until(async()=>findCachedOffer(await since(a),latest.origin),'ESP32没有收到来电 offer',8500);
 match.ringAt=line.slice(0,26);
};
async function answerIncoming(a,c){
 await waitOffer(a,c);
 await command('cmd answer');
 await until(async()=> (await since(a)).some(l=>deviceAnswer.test(l)), '设备未执行接听');
}
async function cleanup(a,connectedCall=false) {
 for(const c of clients){c.captureOffer=false;c.releaseOffer=null;c.injectBundle=false;}
 for(const c of clients) {
  const s=await state(c).catch(()=>null);if(!s)continue;
  if(s.hangup)await click(c,'btnHangup').catch(()=>{});else if(s.answer)await click(c,'btnReject').catch(()=>{});
 }
 const lines=await since(a);
 if ((connectedCall||lines.some(l=>l.includes('通话状态切换')))&&!findMediaClose(lines))await command('cmd close');
}
let consecutiveUndelivered=0;
const noDelivery=/^ESP32没有收到来电 offer$|^网页未?收到设备?来电$|^网页没有收到来电$|^没有全部收到可接听来电$|^设备未先开始呼出$/;
// A worker that dies mid-call leaves the ESP32 owning the previous peer, so a
// fresh offer is rejected while that call is still up. Ask for a close before
// every scenario: an idle device answers "当前已经空闲", a leftover call logs
// the teardown. Both replies prove the device is ready for the next dial.
async function ensureIdle(){
 let outcome;
 // The bridge keeps only a short serial tail, so a confirmation line can
 // rotate out between polls. Re-send the close a few times before failing.
 for(let attempt=1;attempt<=3&&!outcome;attempt++){
  const started=await mark();
  await command('cmd close');
  try{outcome=await until(async()=>deviceIdleOutcome(await since(started)),'设备未确认空闲',2500);}
  catch(error){if(attempt===3)throw Error('设备未确认空闲，无法开始本用例');}
 }
 if(outcome.closed)(report.staleCallRecovery??=[]).push({at:new Date().toISOString(),scenario:report.current?.name,closed:outcome.closed.slice(0,26)});
 await save();
 return await mark();
}
async function run(name,fn,retryTransientRelay=()=>false){
 let a=await mark(),t=Date.now(), offsets=clients.map(c=>c.history.length);
 report.current={name,start:new Date(t).toISOString()};
 await save();
 let result={name,start:new Date(t).toISOString()};
 try{a=await ensureIdle();Object.assign(result,await fn(a,t));result.pass=true;}
 catch(error){
  if(error instanceof MaintenanceStop){
   const beforeClose=await mark();
   await cleanup(beforeClose,true);
   await until(async()=>findMediaClose(await since(beforeClose)),'维护暂停后 ESP32 未确认挂断',7000);
   report.maintenanceStop={...report.current,reason:'测试维护暂停',stoppedAt:new Date().toISOString()};
   delete report.current;
   await save();
   console.log('STOP '+name+': 测试维护暂停');
   return false;
  }
  result.pass=false;result.reason=report.current.recovery?.reason??error.message;if(report.current.samples)result.samples=report.current.samples;if(report.current.rtpDiagnostic)result.rtpDiagnostic=report.current.rtpDiagnostic;result.beforeCleanup=await Promise.all(clients.map(async c=>({name:c.name,...await state(c).catch(()=>({pageUnavailable:true})),stats:await peerStats(c).catch(()=>null)})));await cleanup(a).catch(e=>result.cleanupError=e.message);
 }
 if(report.current.mediaSetup)result.mediaSetup=report.current.mediaSetup;
 if(report.current.turnEvents)result.turnEvents=report.current.turnEvents;
 if(report.current.recovery)result.recovery=report.current.recovery;
 if(report.current.heldOfferFrames!==undefined)result.heldOfferFrames=report.current.heldOfferFrames;
 if(report.current.mediaStartedAtMs) Object.assign(result,{
  mediaStartedAtMs:report.current.mediaStartedAtMs,deviceMediaSamples:report.current.deviceMediaSamples,
 });
 result.durationMs=Date.now()-t;
 const lines=await since(a);
 const match=report.current.offerMatch;
 result.rang=match ? Boolean(match.ringAt) : lines.some(l=>offerCached.test(l));
 result.deviceAccepted=lines.some(l=>deviceAnswer.test(l));
 if(!result.pass)result.iceErrors=await Promise.all(clients.map(async c=>({endpoint:c.name,
  events:(await evalPage(c,()=>window.__voiceIceErrors).catch(()=>[])).filter(event=>event.at>=t)})));
 result.deviceMediaConnections=lines.filter(l=>dtlsOk.test(l)).length;
 result.heldTurnConfirmations=lines.filter(l=>/等待对端 ICE 应答|TURN confirmation arrived before peer ICE reply/.test(l)).length;
 result.unwrappedDtls=lines.filter(l=>/交付完整 DTLS 记录|Delivered complete DTLS record/.test(l)).map(l=>l.match(/\d+ -> \d+ bytes/)?.[0]);
 result.turnPermissionRetries=lines.filter(l=>/WIFI_ICE: TURN CreatePermission retry:/.test(l)).map(l=>l.split('retry: ')[1]);
 result.firmware=lines.filter(l=>firmwareFailure.test(l)||/Cannot start peer worker|esp-aes: Failed to allocate memory|Error creating RestrictedPinnedToCore|MQTT.*队列不可用/.test(l)).slice(-12);
 const wentSilent=!result.pass&&!result.rang&&result.deviceMediaConnections===0&&noDelivery.test(result.reason||'');
 consecutiveUndelivered=wentSilent?consecutiveUndelivered+1:0;
 const ts=line=>line?.slice(0,26);
 result.deviceTimes={ring:match ? match.ringAt : ts(lines.find(l=>offerCached.test(l)||/reason=local_ring/.test(l))),answered:ts(lines.find(l=>deviceAnswer.test(l)||/reason=peer_accepted/.test(l))),connected:ts(lines.find(l=>dtlsOk.test(l))),closed:ts(findMediaClose(lines))};
 if(!result.pass)result.serialEvidence=lines.filter(l=>!/(?:MQTT (?:UP|SUB)|\{"|psw:|user:|credential)/i.test(l)&&/通话状态切换|Offer cached|MQTT_SIG: (?:Failed to parse JSON|Recovered reordered ML307 MQTT offer)|Ml307Mqtt: Discarded .*MQTT publish|PeerConnectionState|Channel bind|USB TURN ChannelBind|USB ICE peer probe|USB TURN using Send Indication|Connection OK|LocalIndication|PeerIndication|Failed to send Permission Request|WIFI_ICE:|VOICE_USB_(?:UDP|LINK):|USB_CELL_DIAG|AGENT:.*(?:Send allocate now|Failed to receive request|Failed to recv retry)|ICE 应答|(?:ICE|DTLS) 控制包|DTLS:|AT_(?:RX_)?DIAG|UART.*overflow|Panic|Guru Meditation|AFE.*full|webrtc_connect_failed|network_4g: 网络状态|Send A:|关闭媒体连接|远端挂断收尾完成|Disconnecting/.test(l)).slice(-85);
 result.endpoints=await Promise.all(clients.map(async(c,i)=>({name:c.name,state:await state(c).catch(error=>({error:error.message})),signals:c.history.slice(offsets[i]).filter(m=>!['ice_response','ice_request','candidate','telemetry'].includes(m.type)),errors:c.errors.slice()})));
 if(!result.pass&&isTransientRelayLookupFailure(result)&&retryTransientRelay()){
  const evidence={reason:result.reason,durationMs:result.durationMs,iceErrors:result.iceErrors,endpoints:result.endpoints,
   deviceTimes:result.deviceTimes,serialEvidence:result.serialEvidence,firmware:result.firmware};
  delete report.current;await save();
  throw new TransientRelayRetry(evidence);
 }
 if (report.rounds.length%5===0 && (await state(clients[0])).peer==='none') {
  const heapAnchor=await mark().catch(()=>'');
  await command('i').catch(()=>{});await sleep(500);
  const points=await since(heapAnchor).catch(()=>[]);
  const heap=points.findLast(l=>/SYS_STATE: MEM Avail:/.test(l))?.match(/IRam:(\d+).*PSRam:(\d+)/);
  if(heap)result.idleHeap={internal:Number(heap[1]),psram:Number(heap[2])};
 }
 report.rounds.push(result); delete report.current; await save();
 console.log((result.pass?'PASS':'FAIL')+' '+name+': '+(result.reason||JSON.stringify({holdMs:result.holdMs,hangupMs:result.hangupMs,winner:result.winner,rejected:result.rejected}))+(result.firmware.length?' [firmware log captured]':''));
 if(stopOnPanic&&result.firmware.some(l=>/Guru Meditation|Interrupt wdt timeout/.test(l))) throw Error('ESP32 panic stopped the suite');
 await sleep(report.targetMinutes ? Math.max(2800, 13500-(Date.now()-t)) : 3000);
}
async function single(c,a){
 await dial(c);await answerIncoming(a,c);
 return hold(c,a,await linked(c,a));
}
const save=()=>writeReport(path,report);
try {
 if (mqttRelay) {
  await mqttRelay.connect();
  report.mqttTransport.status='connected';
  report.mqttTransport.connectedAt=new Date().toISOString();
 }
 const e=await add(edge,'Edge-A');
 if (mqttRelay) {
  const servers=await evalPage(e,()=>getIceServers());
  assert(Array.isArray(servers)&&servers.length,'网页未取得 ICE 配置');
  await e.mqttFallbackTail;
  assert(mqttIceResponse,'未缓存用于设备下行回退的 ICE 响应');
 }
 const relayPreflight=await probeRelay(e);
 report.relayPreflight=relayPreflight;
 await save();
 const relayPreflightError=relayPreflightFailure(relayPreflight);
 assert(!relayPreflightError,relayPreflightError);
 // The registered page queries the device without changing its saved speaker setting.
 const speaker=mqttRelay ? {
  muted:Boolean((await mqttRelay.speakerState()).data?.muted),
  transport:'device-topic-fallback'
 } : await e.page.waitForFunction(()=>typeof speakerMuted==='boolean'?{muted:speakerMuted}:null,
  undefined,{timeout:9000}).then(value=>value.jsonValue()).catch(error=>{
   if(error.name!=='TimeoutError')throw error;
   throw Error('设备未确认扬声器状态，已停止静音拨测');
  });
 assert(speaker.muted,'设备扬声器未静音，已停止拨测');
 report.deviceSpeakerMuted=true;
 const f=await add(ff,edgeOnly?'Edge-B':'Firefox-B'), g=await add(ff,edgeOnly?'Edge-C':'Firefox-C');
 const simultaneous=async(a,t)=>{
  await dialTogether(clients);
  await until(()=>clients.filter(c=>reject(c,t,'busy')).length>=2,'没有向两个竞争来电返回占线',9000);
  const busy=clients.filter(c=>reject(c,t,'busy'));assert.equal(busy.length,2);
  const winner=clients.find(c=>!busy.includes(c));
  const evidence={};
  if(report.current)report.current.offerMatch=evidence;
  const ring=await until(async()=>{
   const lines=await since(a);
   return lines.find(l=>offerCached.test(l))??lines.find(l=>/-> incoming, reason=remote_offer\b/.test(l));
  },'ESP32没有确认竞争来电已响铃',3000);
  evidence.ringAt=ring.slice(0,26);
  await command('cmd answer');
  await until(async()=> (await since(a)).some(l=>deviceAnswer.test(l)), '设备未执行接听');
  return {winner:winner.name,rejected:busy.map(c=>c.name),...await hold(winner,a,await linked(winner,a))};
 };
 const duringCall=async(a)=>{
  await dial(f);await answerIncoming(a,f);const at=await linked(f,a);
  return {winner:f.name,rejected:[e.name,g.name],...await hold(f,a,at,async()=>{
   await dialTogether([e,g]);
   await until(()=>reject(e,at,'busy')&&reject(g,at,'busy'),'通话中后来两端未收到占线',2800);
   assert.equal((await state(f)).peer,'connected','后来来电抢断了原通话');
  })};
 };
 const answerRace=async(a,t)=>{
  await command('cmd ring');
  await until(async()=> (await Promise.all(clients.map(state))).every(s=>s.answer),'没有全部收到可接听来电',9500);
  const ids=clients.map(c=>incoming(c)?.id);assert(ids[0]&&new Set(ids).size===1,'不同端未收到同一来电ID');
  await Promise.allSettled(clients.map(c=>click(c,'btnAnswer')));
  await until(()=>clients.filter(c=>reject(c,t,'answered_elsewhere')).length>=2,'其他两端没有收到已接听提示',9500);
  const losers=clients.filter(c=>reject(c,t,'answered_elsewhere'));
  const winner=clients.find(c=>!losers.includes(c));
  const res=await hold(winner,a,await linked(winner,a),async()=>{
   for(const c of losers){const s=await state(c);assert(!s.answer&&!s.hangup&&s.peer==='none',c.name+' 落败后仍有媒体/操作');}
  });
  assert.equal((await since(a)).filter(l=>dtlsOk.test(l)).length,1,'设备建立多条媒体连接');
  for(const c of losers){const lost=reject(c,t,'answered_elsewhere');assert(!c.history.some(m=>m.dir==='out'&&['answer','bye','customized'].includes(m.type)&&m.t>lost.t),'抢接失败后仍发出了旧消息');}
  return {winner:winner.name,rejected:losers.map(c=>c.name),...res};
 };
 const rejectThenAnswer=async(a,t)=>{
  await command('cmd ring');await until(async()=> (await Promise.all(clients.map(state))).every(s=>s.answer),'没有全部收到可接听来电');
  await click(e,'btnReject');await sleep(350);assert((await state(f)).answer&&(await state(g)).answer,'一端拒接影响其他来电端');
  await click(f,'btnAnswer');await until(()=>reject(g,t,'answered_elsewhere'),'第三端没有收到已接听提示');
  return {winner:f.name,rejected:[e.name,g.name],...await hold(f,a,await linked(f,a))};
 };
 const callerFirst=async(a,t)=>{
  await dial(f);await waitOffer(a,f);
  await command('cmd ring');
  await until(async()=> (await since(a)).some(l=>/当前状态 incoming 不允许再次呼出/.test(l)),'设备没有保留先到的来电');
  assert(!reject(f,t,'crossed'),'首个来电被误判为交叉');
  await command('cmd answer');
  return {winner:f.name,firstCallPreserved:true,...await hold(f,a,await linked(f,a))};
 };
 const crossed=async(a,t)=>{
  f.captureOffer=true;
  f.heldOfferFrames=0;
  await dial(f,true);
  await command('cmd ring');
  await until(async()=> (await since(a)).some(l=>/reason=local_ring/.test(l)),'设备未先开始呼出');
  await until(()=>clients.some(c=>c.history.some(m=>
   m.dir==='in'&&m.type==='call_alert'&&m.t>=t)),'设备呼出尚未进入信令路由',5000);
  assert(f.releaseOffer,'网页 offer 未被测试捕获');
  report.current.heldOfferFrames=f.heldOfferFrames;
  await f.releaseOffer();
  const cancelDeadline=Date.now()+9000;
  await until(()=>reject(f,t,'crossed'),'交叉呼叫没有收到明确的重拨提示',9000);
  await until(async()=> (await state(f)).status==='双方同时呼叫，请重拨','页面没有显示交叉呼叫提示',2500);
  await until(async()=>findCrossedStop(await since(a)),'ESP32没有退出交叉呼叫',Math.max(1,cancelDeadline-Date.now()));
  assert.equal((await since(a)).filter(l=>dtlsOk.test(l)).length,0,'交叉呼叫错误建立了媒体');
  assert(!f.history.some(m=>m.dir==='in'&&m.type==='answer'&&m.t>=t),'取消期间仍将旧信令发为应答');
  await sleep(2800);const next=await mark();
  const result=await single(f,next);
  return {winner:f.name,resolvedWithoutMedia:true,redialPassed:true,heldOfferFrames:f.heldOfferFrames,...result};
 };
 const steadyCases=[['Edge 单端保持通话',a=>steadyCall(e,a)],['Firefox 单端保持通话',a=>steadyCall(g,a)]];
 const shortCases=[
 ['Edge 呼入',a=>single(e,a)], [edgeOnly?'Edge 第二端呼入':'Firefox 呼入',a=>single(f,a)],
 ['三端同时呼入',simultaneous], ['设备呼出、三端抢接',answerRace],
 ['Edge 呼入',a=>single(e,a)], ['通话中两端插呼',duringCall],
 [edgeOnly?'Edge 第三端呼入':'Firefox 呼入',a=>single(g,a)], ['设备呼出、一端拒接另一端接听',rejectThenAnswer],
 ['Edge 呼入',a=>single(e,a)], ['三端同时呼入',simultaneous],
 ['真正交叉呼叫后重拨',crossed], ['设备呼出、三端抢接',answerRace], ['保留先到来电并接听',callerFirst]
 ];
 const selectedSteady=edgeOnly?steadyCases.slice(0,1):process.env.VOICE_TEST_ONLY_FIREFOX==='1'?steadyCases.slice(1):steadyCases;
 const cases=steadyMs&&!steadyFirst?selectedSteady:shortCases;
 report.phase='running'; report.testStarted=new Date().toISOString(); await save();
 let outage=null,lastHourly=0,readiness='starting';
 async function snapshot() {
  const hour=Math.floor(Date.now()/3600000);
  if(lastHourly===hour)return;
  const rounds=report.rounds.filter(r=>Date.parse(r.start)>=Date.now()-3600000);
  const failures={};for(const r of rounds)if(!r.pass){const reason=r.reason?.split('\n')[0]||'unknown';failures[reason]=(failures[reason]||0)+1;}
  await fs.appendFile(process.env.VOICE_TEST_HOURLY,JSON.stringify({at:new Date().toISOString(),checked:rounds.length,passed:rounds.filter(r=>r.pass).length,failures,permissionRetries:rounds.flatMap(r=>r.turnPermissionRetries||[]),readiness,active:report.current?.name??null,outage:outage?.since??null})+'\n');
  lastHourly=hour;
 }
 const hourly=setInterval(()=>snapshot().catch(e=>console.error('Hourly summary:',e.message)),10000);hourly.unref();
 async function verifySignaling() {
  const a=await mark();
  const started=Date.now();
  const probe={at:new Date(started).toISOString(),ok:false};
  try{
   await dial(e);await waitOffer(a,e);probe.ok=true;
  } catch(error) {probe.reason=error.message.split('\n')[0];}
  finally{await cleanup(a).catch(()=>{});await fs.appendFile(path.replace(/\.json$/, '.probes.jsonl'),JSON.stringify(probe)+'\n');}
  if(!probe.ok)throw Error(probe.reason);
 }
 async function requireOnline() {
  while(Date.now()+35000<deadline && !stopping()) {
   try{
    const lines=await logs();const last=lines.at(-1)||'',clock=Date.parse(last.split(' ')[0]);
    if(/Entering gdb stub|Guru Meditation/.test(last))throw Error('device panic');
    if(!Number.isFinite(clock)||Date.now()-clock>30000)throw Error('device console inactive');
    const lastBoot=lines.findLastIndex(l=>/rst:0x|Guru Meditation/.test(l));
    if(lastBoot>=0 && !lines.slice(lastBoot+1).some(l=>/RADAR_TELEMETRY: published|MQTT.*订阅成功/.test(l)))throw Error('device still reconnecting after reset');
    // A broker outage drops the device's signaling session, after which every
    // dial fails with a delivery error. Report it as a service outage and wait
    // for the reconnect instead of recording a run of fake scenario failures.
    const signaling=signalingFailure(lines);if(signaling)throw Error(signaling);
    if(consecutiveUndelivered>=3){await verifySignaling(); consecutiveUndelivered=0;}
    if(outage){outage.restored=new Date().toISOString();outage=null;await save();}
    readiness='online';await snapshot();return true;
   } catch(error){
    readiness=error.message;
    if(!outage){outage={since:new Date().toISOString(),reason:readiness};(report.serviceOutages??=[]).push(outage);await save();}
    await idleFor(consecutiveUndelivered>=3 ? 120000 : 10000);
   }
  }
  return false;
 }
 const deviceReject=async(a,t)=>{
  const client=e;
  await dial(client);await waitOffer(a,client);await command('cmd reject');
  const response=await until(()=>client.history.find(m=>m.dir==='in'&&m.type==='reject'&&m.t>=t),'网页未收到设备拒接结果',9000);
  assert(!(await since(a)).some(l=>dtlsOk.test(l)),'拒接仍建立了媒体');
  return {rejectReason:response.reason||null};
 };
 const cancelIncoming=async(a)=>{
  await dial(e);await waitOffer(a,e);await click(e,'btnHangup');
  await until(async()=> (await since(a)).some(l=>/Received bye|reason=remote_bye|远端挂断收尾完成/.test(l)),'设备未收到来电取消',7000);
  assert(!(await since(a)).some(l=>dtlsOk.test(l)),'取消仍建立了媒体');
  return {canceled:true};
 };
 const short=[...shortCases,['设备拒接',deviceReject],['网页拨出后取消',cancelIncoming]];
 const regular=[...short, ['设备呼出、Edge 接听',async a=>{await command('cmd ring');await until(async()=>(await state(e)).answer,'网页未收到设备来电');await click(e,'btnAnswer');return hold(e,a,await linked(e,a));}]];
 const selectedRegular=onlyCrossed?shortCases.filter(([name])=>name==='真正交叉呼叫后重拨'):regular;
 assert(!onlyCrossed||selectedRegular.length===1,'Crossed-call-only mode did not select exactly one scenario');
 report.onlyCrossed=onlyCrossed;
 let i=0, cycle=0;
 async function idleFor(ms) {
  let anchor=await mark().catch(()=>''), absent=false;
  const target=Math.min(deadline,Date.now()+ms);
  while(Date.now()<target && !stopping()){
   await sleep(Math.min(5000,target-Date.now()));
   try{const newer=await since(anchor);anchor=newer.at(-1)||anchor;if(absent){report.idleEvents??=[];report.idleEvents.push({at:new Date().toISOString(),kind:'console-restored'});await save();}absent=false;const text=newer.filter(l=>/Guru Meditation|Brownout detector|rst:0x|wifi:state:.*-> init|VOICE_AFE: Reserved/.test(l));if(text.length){report.idleEvents??=[];report.idleEvents.push(...text.map(line=>({at:line.slice(0,26),kind:'device-event',detail:line.slice(27,240)})));await save();}}catch{if(!absent){absent=true;report.idleEvents??=[];report.idleEvents.push({at:new Date().toISOString(),kind:'console-unavailable'});await save();}}
  }
 }
 const active=(reserveMs=35000)=>Date.now()+reserveMs<deadline && !stopping();
 const attempt=async(name,fn,reserveMs)=>{
 const roundName=`${++i}. ${name}`;
 let transientRetry=0;
 for(;;){
  for(const c of clients){
   await recoverPage(c,openPage,async event=>{
    (report.runnerErrors??=[]).push({...event,scenario:name,detail:event.reason,
     reason:`${event.endpoint} 拨测页面失去响应；${event.recovered?'独立会话已重建':'会话重建失败'}`});
    await save();
   });
   if(!active(reserveMs))return false;
  }
  try{
   if(await run(roundName,fn,()=>transientRetry<transientRelayRetryDelays.length)===false)return false;
   return true;
  }catch(error){
   if(error instanceof TransientRelayRetry&&transientRetry<transientRelayRetryDelays.length){
    const retryAfterMs=transientRelayRetryDelays[transientRetry++];
    (report.transientRelayRetries??=[]).push({at:new Date().toISOString(),scenario:name,round:roundName,
     attempt:transientRetry,retryAfterMs,...error.evidence});
    await save();
    await idleFor(retryAfterMs);
    continue;
   }
   report.runnerErrors??=[];report.runnerErrors.push({at:new Date().toISOString(),scenario:name,reason:error.message.split('\n')[0]});delete report.current;await save();await idleFor(20000);
   return true;
  }
 }
 };
 const targetShort=Number(process.env.VOICE_TEST_ROUNDS||(onlyCrossed?10:100));
 const testLong=async(deviceCalls)=>{
  if(!active()||!await requireOnline()||deadline-Date.now()<longDuration+45000)return false;
  steadyMs=longDuration;
  process.env.VOICE_TEST_DEVICE_CALLS=deviceCalls?'1':'0';
  return attempt(`${deviceCalls?'设备呼出':'Edge 呼入'} ${longDuration/60000} 分钟`,a=>steadyCall(e,a),longDuration+45000);
 };
 let shortDone=0,longDone=0;
 while(shortDone<targetShort && active()){
  if(!await requireOnline())break;
  const [name,fn]=selectedRegular[shortDone%selectedRegular.length];
  if(!await attempt(name,fn))break;
  shortDone++;
  if(!onlyCrossed){
   if(oneLong){
    if(shortDone===Math.min(8,targetShort) && await testLong(oneLong==='device'))longDone++;
   }else{
    if(shortDone===8 && await testLong(false))longDone++;
    if(shortDone===Math.ceil(targetShort/2) && await testLong(true))longDone++;
  }
  }
 }
 report.shortAttempted=shortDone;
 report.longAttempted=longDone;
 clearInterval(hourly);
 const expectedLong=onlyCrossed?0:(oneLong?1:2);
 report.phase=stopping()?'stopped':shortDone===targetShort&&longDone===expectedLong?'complete':'incomplete';

} catch(error) {
 report.phase='interrupted';report.interruption=error.message;process.exitCode=1;
 if (mqttRelay && report.mqttTransport.status!=='connected') {
  report.mqttTransport.status='error';
  report.mqttTransport.error=error.message.split('\n')[0];
 }
} finally {
 await Promise.allSettled(clients.map(c=>c.mqttFallbackTail));
 mqttRelay?.close();
 await Promise.allSettled([...new Set([edge,ff])].map(browser=>browser.close()));
 traceSocket?.close();traceUp?.close();
 report.finished=new Date().toISOString();
 if(edgeUdpTrace) report.edgeUdpTrace=await edgeUdpTrace.finish([...report.rounds,report.current,report.maintenanceStop])
  .catch(error=>({status:'error',reason:error.message}));
 delete report.current;await save();
 console.log('DONE',report.rounds.filter(r=>r.pass).length,'/',report.rounds.length,path);
}
