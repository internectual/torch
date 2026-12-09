const net=require('node:net');
const assert=require('node:assert/strict');
const pp=require(process.env.TORCH_PUPPETEER || 'puppeteer');
const [, , web, consolePort]=process.argv;
const delay=t=>new Promise(r=>setTimeout(r,t));
(async()=>{
 const socket=net.createConnection({host:'127.0.0.1',port:Number(consolePort)});
 let log='', browser, socketError;
 socket.on('error',error=>{socketError=error});
 socket.on('data',s=>{log+=s.toString()});
 const wait=async needle=>{for(let i=0;i<150;i++){if(socketError)throw socketError;if(log.includes(needle))return;await delay(120)}throw Error(log.slice(-1500));};
 const cmd=async (line,id)=>{socket.write(line+' echo("REPLAY_ACK_'+id+'");\r\n');await wait('REPLAY_ACK_'+id+'\0');};
 try{
  await wait('Enter Password:');
  socket.write('render-stack-fixture\r\n');
  await wait('% ');
  await cmd('playdemo("data/base/recordings/fixture.rec"); pauseDemo(); seekDemoTime(5);',1); await wait('Demo seeked to block');
  browser=await pp.launch({headless:true,args:['--disable-background-networking','--enable-unsafe-swiftshader','--use-angle=swiftshader','--disable-dev-shm-usage','--disable-background-timer-throttling','--disable-renderer-backgrounding']});
  const mixed=process.env.TORCH_SNAPSHOT_MIXED==='1';
  const timeout=mixed?180_000:75_000;
  const stressSnapshot=process.env.TORCH_SNAPSHOT_STRESS==='1';
  const legacyFlow=process.env.TORCH_SNAPSHOT_LEGACY==='1';
  const clearCache=process.env.TORCH_SNAPSHOT_CLEAR==='1';
  assert(!(stressSnapshot&&legacyFlow));
  assert(!mixed||(!stressSnapshot&&!legacyFlow&&!clearCache),'Mixed mode sets all three viewer capabilities itself');
  const makeViewer=async (stress, legacy, clear, hold=false)=>{
    const p=await browser.newPage(), errors=[];
    p.on('console',msg=>{if(msg.type()==='error'&&!msg.location().url.endsWith('/favicon.ico'))errors.push(msg.text());});
    p.on('pageerror',e=>errors.push(String(e)));
    await p.evaluateOnNewDocument((stress, legacy, clearCache, hold)=>{
      if(stress||legacy||clearCache||hold){
        const transport=window.snapshotTransport={connections:0,beforeAck:0,released:false};
        const NativeSocket=window.WebSocket, send=NativeSocket.prototype.send;
        window.WebSocket=class extends NativeSocket {
          constructor(url,...args){
            const endpoint=new URL(url);
            const vision=endpoint.pathname.startsWith('/ws/play');
            if(vision&&legacy)endpoint.searchParams.delete('snaptex');
            if(vision&&(legacy||clearCache))endpoint.searchParams.delete('snaptexevict');
            super(endpoint,...args);
            if(!vision)return;
            transport.connections++;
            this.addEventListener('message',e=>{
              if(typeof e.data!=='string'&&!transport.released)transport.beforeAck++;
            });
          }
          send(data){
            const msg=typeof data==='string'?JSON.parse(data):null;
            if(msg?.t!=='renderAck')return send.call(this,data);
            if(legacy)return;
            if((!stress&&!hold)||!msg.n||transport.released)return send.call(this,data);
            transport.held=data; // Cumulative ACK: only the newest is needed.
            transport.release=()=>{
              transport.released=true;
              if(this.readyState===NativeSocket.OPEN)send.call(this,transport.held);
            };
            if(!hold&&!transport.timer)transport.timer=setTimeout(transport.release,1600);
          }
        };
      }
      const gl=WebGL2RenderingContext.prototype, get=gl.getUniformLocation, u3=gl.uniform3fv;
      const names=new WeakMap(), states=new WeakMap();
      const u1=gl.uniform1fv, uInt=gl.uniform1iv, use=gl.useProgram, draw=gl.drawArrays;
      let active=null, spriteActive=false;
      window.trace={sky:[],ground:[],water:null,spriteBatches:0};
      const spritePrograms=new WeakSet();
      if(hold||legacy||clearCache){
        const spriteShaders=new WeakSet();
        const source=gl.shaderSource, attach=gl.attachShader;
        gl.shaderSource=function(shader,code){
          if(code.includes('FragColor = vColor * tex;')&&code.includes('uUseTexture'))spriteShaders.add(shader);
          return source.call(this,shader,code);
        };
        gl.attachShader=function(program,shader){
          if(spriteShaders.has(shader))spritePrograms.add(program);
          return attach.call(this,program,shader);
        };
      }
      gl.useProgram=function(program){
        active=states.get(program);
        spriteActive=spritePrograms.has(program);
        return use.call(this,program);
      };
      gl.getUniformLocation=function(program,name){
        const loc=get.call(this,program,name);
        if(loc) {
          if(!states.has(program)) states.set(program,{});
          names.set(loc,[name,states.get(program)]);
        }
        return loc;
      };
      gl.uniform1fv=function(loc,v,...rest){
        const binding=names.get(loc);
        if(binding?.[0]==='uModernSeconds') binding[1].waterTime=v[0];
        return u1.call(this,loc,v,...rest);
      };
      gl.uniform1iv=function(loc,v,...rest){
        const binding=names.get(loc);
        if(binding?.[0]==='uModernWater') binding[1].modernWater=!!v[0];
        return uInt.call(this,loc,v,...rest);
      };
      gl.drawArrays=function(...args){
        if(spriteActive&&args[2]>=300)window.trace.spriteBatches++;
        if(active?.modernWater&&Number.isFinite(active.waterTime))
          window.trace.water=active.waterTime;
        return draw.apply(this,args);
      };
      gl.uniform3fv=function(loc,v,...rest){
        const name=names.get(loc)?.[0], t=window.trace;
        if(name==='uUVOffset') t.sky.push([...v]);
        if(name==='uCloudShadowOffset') t.ground.push([...v]);
        if(t.sky.length>36)t.sky.shift();
        if(t.ground.length>36)t.ground.shift();
        return u3.call(this,loc,v,...rest);
      };
    },stress,legacy,clear,hold);
    const open=()=>p.goto('http://127.0.0.1:'+web+'/play.html');
    const get=async min=>{
      try{
        await p.waitForFunction(min=>window.__torchPlayer?.stats.frames>=min,{timeout,polling:100},min);
      }catch(error){
        const status=await p.evaluate(()=>({stats:window.__torchPlayer?.stats,transport:{
          connections:window.snapshotTransport?.connections,beforeAck:window.snapshotTransport?.beforeAck,
        }}));
        throw Error('Viewer did not draw '+min+' frames: '+JSON.stringify({legacy,clear,hold,status,errors}),{cause:error});
      }
      return p.evaluate(()=>({trace:window.trace,stats:window.__torchPlayer.stats}));
    };
    return {p,errors,open,get};
  };
  if(mixed){
    const modern=await makeViewer(false,false,false,true);
    const clear=await makeViewer(false,false,true);
    const legacy=await makeViewer(false,true,false);
    const viewers=[modern,clear,legacy];
    await Promise.all(viewers.map(v=>v.open()));
    // The newest protocol does not ACK past its first window until both
    // older viewers independently finish bootstrapping and draw a scene.
    const ready=await Promise.all([clear.get(3),legacy.get(3)]);
    const stalled=await modern.p.evaluate(()=>({
      beforeAck:snapshotTransport.beforeAck, released:snapshotTransport.released,
      held:!!snapshotTransport.held, frames:window.__torchPlayer?.stats.frames,
    }));
    assert.deepEqual(stalled,{beforeAck:3,released:false,held:true,frames:0});
    const verify=async (viewer,{stats},mode)=>{
      const {connections}=await viewer.p.evaluate(()=>snapshotTransport);
      assert.deepEqual(viewer.errors,[]);
      assert.equal(connections,1,'Viewer reconnected during mixed playback');
      assert.equal(stats.glErrors,0);
      assert.equal(stats.textureReferences>0,mode!==2,'Viewer received the wrong texture encoding');
      assert.equal(stats.textureEvictions>0,mode===0,'Viewer received the wrong eviction protocol');
      console.log(['Selective eviction','Clear-only','Legacy inline'][mode],stats);
    };
    await verify(legacy,ready[1],2);
    await verify(clear,ready[0],1);
    // Both older modes proved playback while the newest was stalled.
    // Release the software GPU contexts before exercising its recovery.
    await Promise.all([clear.p.close(),legacy.p.close()]);
    await modern.p.evaluate(()=>snapshotTransport.release());
    console.log('Both older viewers drew while the newest was stalled:',stalled);
    const first=[await modern.get(3),...ready];
    const phase=({trace})=>({sky:trace.sky.at(-1),ground:trace.ground.at(-1),water:trace.water});
    const checkPhase=samples=>{
      const reference=phase(samples[0]);
      assert(reference.sky&&reference.ground,'Modern sky did not draw');
      if(process.env.TORCH_REPLAY_REQUIRE_WATER==='1')assert(Number.isFinite(reference.water));
      for(const sample of samples)assert.deepEqual(phase(sample),reference,'Viewers disagree on paused replay phase');
      return reference;
    };
    const original=checkPhase(first);
    if(process.env.TORCH_REPLAY_REQUIRE_SPRITES==='1')
      for(const {trace} of first)assert(trace.spriteBatches>0,'Viewer did not draw batched sprites');
    // Confirm the resumed viewer can still seek in either direction.
    const seek=async (time,id,atOriginal)=>{
      await cmd('seekDemoTime('+time+');',id);
      await modern.p.waitForFunction((offset,same)=>{
        const ground=window.trace.ground.at(-1);
        return ground&&ground.every((x,i)=>x===offset[i])===same;
      },{timeout,polling:100},original.ground,atOriginal);
      const current=await modern.get(3);
      return modern.get(current.stats.frames+3);
    };
    const advanced=await seek(11,2,false);
    const next=phase(advanced);
    assert.notDeepEqual(next.ground,original.ground);
    if(Number.isFinite(original.water))assert(next.water>original.water);
    const returned=await seek(5,3,true);
    assert.deepEqual(phase(returned),original);
    await verify(modern,returned,0);
    return;
  }
  const {p,errors,open,get}=await makeViewer(stressSnapshot,legacyFlow,clearCache);
  await open();
  let a=await get(3); let b=await get(a.stats.frames+3);
  if(legacyFlow){
    const {connections}=await p.evaluate(()=>window.snapshotTransport);
    assert.equal(connections,1,'Older viewer reconnected during bootstrap');
    assert.deepEqual(errors,[]);
    assert.equal(b.stats.glErrors,0);
    assert.equal(b.stats.textureReferences,0,'Legacy viewer received texture references');
    assert.equal(b.stats.textureEvictions,0,'Legacy viewer received texture evictions');
    assert(b.trace.sky.at(-1)&&b.trace.ground.at(-1),'Older viewer did not draw the Modern sky');
    if(process.env.TORCH_REPLAY_REQUIRE_WATER==='1')assert(Number.isFinite(b.trace.water));
    console.log('Older viewer: one connection and replayed frames without ACKs',b.stats);
    return;
  }
  await cmd('screenShot("replay-five.png");',2);
  await cmd('seekDemoTime(11);',3);
  let c=await get(b.stats.frames+7);
  await cmd('seekDemoTime(5);',4);
  let d=await get(c.stats.frames+7);
  await cmd('screenShot("replay-back-to-five.png");',5);
  const val=x=>({sky:x.trace.sky.at(-1),ground:x.trace.ground.at(-1),water:x.trace.water,stats:x.stats});
  let out=[a,b,c,d].map(val); console.log(JSON.stringify(out));
  const seeks = [...log.matchAll(/Demo seeked to block (\d+)\x00/g)].map(m=>Number(m[1]));
  console.log('Seek blocks:', seeks);
  assert(seeks.length===3 && seeks[0]>0 && seeks[0]<seeks[1] && seeks[0]===seeks[2]);
  assert.deepEqual(errors,[]);
  assert(d.stats.glErrors===0);
  if(stressSnapshot){
    const transport=await p.evaluate(()=>window.snapshotTransport);
    console.log('Snapshot transport:',transport);
    assert.equal(transport.connections,1,'Vision reconnected during bootstrap');
    assert(transport.released,'No snapshot ACK was exercised');
    if(process.env.TORCH_SNAPSHOT_REQUIRE_TEXTURE_REFS==='1')
      assert(d.stats.textureReferences>0,'Snapshot texture references were not exercised');
    assert(transport.beforeAck>0&&transport.beforeAck<=3,'Too many snapshot packets arrived without browser ACKs');
  }
  if(clearCache){
    assert(d.stats.textureReferences>0,'Cached viewer did not receive texture references');
    assert.equal(d.stats.textureEvictions,0,'Cached viewer received selective evictions');
  }
  if(process.env.TORCH_SNAPSHOT_REQUIRE_EVICTIONS==='1')
    assert(d.stats.textureEvictions>0,'Selective texture eviction was not exercised');
  for(const x of out)assert(x.sky&&x.ground,'Did not observe both cloud uniforms');
  assert.deepEqual(out[0].sky,out[1].sky,'sky drifted while paused');
  assert.deepEqual(out[0].ground,out[1].ground,'cloud shadow drifted while paused');
  assert.notDeepEqual(out[0].ground,out[2].ground,'seeking forward did not advance cloud shadow');
  assert.deepEqual(out[0].sky,out[3].sky,'sky changed after seeking back to the same timestamp');
  assert.deepEqual(out[0].ground,out[3].ground,'cloud shadow changed after seeking back to the same timestamp');
  if(process.env.TORCH_REPLAY_REQUIRE_WATER==='1' || out[0].water!==null){
    assert(Number.isFinite(out[0].water),'Recording did not exercise a Modern water draw');
    assert.equal(out[0].water,out[1].water,'Modern water clock drifted while paused');
    assert(out[2].water>out[0].water,'Modern water clock did not seek forward');
    assert.equal(out[3].water,out[0].water,'Modern water clock did not return to the same timestamp');
  }
 }finally{socket.destroy();if(browser)await browser.close()}
})().catch(e=>{console.error(e);process.exitCode=1});
