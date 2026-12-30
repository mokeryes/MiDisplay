// MGT1. Shared by Node and the offline browser worker. No networking or dependencies.
function mouseAnalysis() {
  'use strict';
  const stages = {1:'Mac 回调',2:'Mac 入队',3:'开始发送',4:'发送返回',5:'Windows 收包',
    6:'注入入队',7:'提交注入',8:'注入返回',9:'直连输入',10:'净零抵消',11:'助手批次',12:'迟到确认',90:'开始',91:'结束',92:'缓冲区溢出'};
  const labels = {
    tap:'Mac 事件 → 回调', prepare:'回调 → 入队', queue:'入队 → 开始发送', send:'发送调用',
    wire:'发送 → 收包估计', err:'双端时钟误差窗', accept:'收包 → 注入入队',
    stateLock:'Windows 状态锁等待', queueLock:'Windows 注入锁等待', wait:'首条排队 → 提交',
    inject:'注入提交 → 返回', helper:'底层批次发送耗时', local:'首条收包 → 注入返回',
    total:'原始事件 → 注入返回估计', click:'按键入发送队列 → 注入返回估计',
    rawGap:'Mac 事件间隔', outGap:'发送间隔', inGap:'收包间隔', endGap:'注入返回间隔',
    pipeToHelper:'提交 → 助手收到',helperQueue:'助手排队',desktop:'助手桌面检查',
    preSend:'助手出队 → 首次注入',sendSpan:'批内首次开始 → 最后返回',postSend:'助手注入返回 → 回复',
    ackReturn:'助手回复 → 客户端完成',helperGap:'助手批次开始注入间隔',
    directGap:'直连 WM_INPUT 间隔', frame:'帧时间'
  };
  const bits = {seq:1, sync:2, error:4, button:8, down:16, rawMove:32, unconfirmed:64};
  const metrics = Object.keys(labels);
  const num64 = (v,o) => v.getInt32(o+4,true)*4294967296+v.getUint32(o,true);
  const human = {mac:'Mac',win:'Windows',direct:'直连'};
  function decode(v, i, r) {
    const o=i*64;
    r.stage=v.getUint16(o+4,true); r.flags=v.getUint16(o+6,true);
    r.sid=v.getUint32(o+8,true); r.seq=v.getUint32(o+12,true); r.last=v.getUint32(o+16,true);
    r.n=v.getUint32(o+20,true); r.x=v.getInt32(o+24,true); r.y=v.getInt32(o+28,true);
    r.t=num64(v,o+32); r.u=num64(v,o+40); r.aux=num64(v,o+48);
    r.eps=v.getUint32(o+56,true); r.id=v.getUint32(o+60,true);
    return r;
  }
  function openTrace(bytes) {
    const v=new DataView(bytes.buffer,bytes.byteOffset,bytes.byteLength);
    if (!v.byteLength || v.byteLength%64) throw Error('文件为空或末条不完整。请先停止采集并等待写入完成。');
    const f={v, size:v.byteLength/64, kind:'', first:Infinity, last:0, offset:null, counts:{},
      starts:0, ends:0, drops:0, failures:0, buttons:0, unsequenced:0, motion:0};
    const r={};
    for(let i=0;i<f.size;i++) {
      if(v.getUint32(i*64,true)!==0x3154474d) throw Error('MGT1 标识不匹配，记录 '+(i+1));
      decode(v,i,r);
      if(!stages[r.stage] || !Number.isSafeInteger(r.t) || r.t<0 || !Number.isSafeInteger(r.u) ||
        !Number.isSafeInteger(r.aux)) throw Error('无法识别的记录或时间戳，记录 '+(i+1));
      if(r.stage===90){f.starts++; continue;}
      if(r.stage===91){f.ends++; continue;}
      if(r.stage===92){f.drops+=r.n; continue;}
      const kind=r.stage<=4?'mac':r.stage===9?'direct':'win';
      if(f.kind && kind!==f.kind) throw Error('同一文件混入多个采集端');
      f.kind=kind;
      if(r.flags&bits.error) f.failures++;
      if(r.stage>=2 && r.stage<=8 && !(r.flags&bits.seq)) f.unsequenced++;
      if((r.flags&bits.sync) && r.u>0 && f.offset===null) f.offset=r.u-r.t;
      if(r.flags&bits.button) f.buttons++;
      else if(r.stage!==11 && r.stage!==12) f.motion++;
      f.counts[r.stage]=(f.counts[r.stage]||0)+1;
      f.first=Math.min(f.first,r.t); f.last=Math.max(f.last,r.t);
    }
    if(!f.kind) throw Error('文件仅有开始或结束标记，没有鼠标事件。');
    return f;
  }
  // Indices store offsets only. Duplicate IDs are ambiguous after reconnect, never guess.
  function index(f,stage) {
    if(!f || !f.counts[stage]) return ()=>null;
    const size=2**Math.ceil(Math.log2(f.counts[stage]*1.6+1));
    const slots=new Uint32Array(size), mask=size-1, v=f.v, raw=stage===1;
    const hash=(s,k)=>(Math.imul(s,0x85ebca6b)^Math.imul(k,0x9e3779b1))&mask;
    function locate(s,k) {
      let p=hash(s,k);
      while(slots[p]) {
        const o=((slots[p]&0x7fffffff)-1)*64;
        if((raw || v.getUint32(o+8,true)===s) && v.getUint32(o+(raw?60:12),true)===k) break;
        p=(p+1)&mask;
      }
      return p;
    }
    for(let i=0;i<f.size;i++){
      const o=i*64;
      if(v.getUint16(o+4,true)!==stage || (!raw && !(v.getUint16(o+6,true)&bits.seq)))continue;
      const k=v.getUint32(o+(raw?60:12),true);
      if(raw && !k)continue;
      const p=locate(raw?0:v.getUint32(o+8,true),k);
      slots[p]=slots[p] ? slots[p]|0x80000000 : i+1;
    }
    return (s,k,r)=>{
      const n=slots[locate(raw?0:s,k)];
      return !n || n>=0x80000000 ? null : decode(v,n-1,r);
    };
  }
  function histogram(){
    const h=new Map();
    let n=0,sum=0,max=0,peakAt=0,over10=0,over50=0;
    return {
      record(us,at){
        if(!n||us>max)peakAt=at;
        h.set(us,(h.get(us)||0)+1); n++; sum+=us; max=Math.max(max,us);
        if(us>10000)over10++;
        if(us>50000)over50++;
      },
      summary(){
        if(!n)return null;
        const keys=Array.from(h.keys()).sort((a,b)=>a-b);
        function q(p){let rank=Math.ceil(n*p);for(const k of keys)if((rank-=h.get(k))<=0)return k;}
        return {n,peakAt,mean:Math.round(sum/n),p50:q(.5),p95:q(.95),p99:q(.99),p999:q(.999),max,over10,over50};
      }
    };
  }
  function frameData(text){
    if(!text)return [];
    const lines=text.trim().split(/\r?\n/);
    if(lines.shift().trim()!=='elapsed_ms,frame_ms')throw Error('帧时间 CSV 表头应为 elapsed_ms,frame_ms');
    let prev=-1;
    return lines.map((line,i)=>{
      const row=line.split(','), [ms,d]=row.map(Number);
      if(row.length!==2||!row[0].trim()||!Number.isFinite(ms)||!Number.isFinite(d)||ms<0||d<0.001||d>86400000||ms<prev)
        throw Error('帧时间 CSV 第 '+(i+2)+' 行无效');
      prev=ms;return [Math.round(ms*1000), Math.round(d*1000)];
    });
  }
  function analyze(inputs, csv=''){
    const fs={}, warnings=[], rows=[], summary={}, distributions={}, frame=frameData(csv);
    for(const bytes of inputs){
      const f=openTrace(bytes);
      if(fs[f.kind])throw Error('同一端只能选择一份记录，比较时请使用对照组');
      fs[f.kind]=f;
    }
    const {mac,win,direct}=fs;
    if(!inputs.length || (direct && (win||mac)))throw Error('请选择一组跨屏记录或一份直连记录');
    const both=!!(mac&&win), align=both&&mac.offset!==null&&win.offset!==null;
    const origin=Math.min(...Object.values(fs).map(f=>f.first+(align?f.offset:0)));
    let duration=0;
    for(const f of Object.values(fs)){
      f.base=align?origin-f.offset:f.first;
      duration=Math.max(duration,f.last-f.base);
      const {v, ...meta}=f;
      rows.push(meta);
      if(f.starts!==1||f.ends!==1||v.getUint16(4,true)!==90||v.getUint16(v.byteLength-60,true)!==91)
        warnings.push(human[f.kind]+' 开始或结束标记异常。请检查截断、中途重启或还在写入的文件。');
      if(f.drops)warnings.push(human[f.kind]+' 采集器丢弃 '+f.drops+' 条记录，统计可能存在偏差。');
      if(f.failures)warnings.push(human[f.kind]+' 有 '+f.failures+' 条记录带失败标记。');
      if(f.unsequenced)warnings.push(human[f.kind]+' 有 '+f.unsequenced+' 条链路记录无序号，仅计入可验证的本地统计。');
    }
    if(both&&!align)warnings.push('双端未同步，时间轴各自从首条事件起算，不可作为单向延迟。');
    if(!both&&!direct)warnings.push('已生成单端报告。补齐另一端才可验证跨机延迟。');
    if(frame.length && frame[frame.length-1][0]>duration+1e6)warnings.push('帧时间超过鼠标记录范围，请核对 CSV 起点。');
    duration=Math.max(duration,frame.length?frame[frame.length-1][0]:0,1);
    if(!Number.isSafeInteger(duration)||duration>86400e6)throw Error('时间轴超过一天，请检查数据来源、时钟及时间单位');
    // At most 2400 time bins. Local raw records stay available for exact drill-down.
    const step=Math.max(1000,Math.ceil((duration+1)/2400));
    const bins=Array.from({length:Math.floor(duration/step)+1},()=>({}));
    const bin=t=>bins[Math.max(0,Math.min(bins.length-1,Math.floor(t/step)))];
    const paths={}, last={}, q={invalid:0,matched:0,unmatched:0,unreliable:0,uncertain:0,
      wireMoves:0,netZero:0,groups:0,inputs:0,checked:0,unchecked:0,mismatch:0,opposed:0,
      queueMax:0,queueSamples:0,queueSum:0,frameFPS:null,
      pathBefore:0,pathAfter:0,missingOrigin:0,clicks:0,largestGroup:0,
      scaledGroups:0,helperBatches:0,unconfirmedBatches:0,lateBatches:0,lateFailures:0};
    const unconfirmed=new Set(), late=new Set();
    for(const key of metrics)distributions[key]=histogram();
    function add(key,d,t){
      if(d<0||!Number.isSafeInteger(d)){q.invalid++;return;}
      distributions[key].record(d,t);
      const b=bin(t);b[key]=Math.max(b[key]||0,d);
    }
    function gap(key,time,t,sid){
      const prev=last[key];
      if(prev && prev.sid===sid)add(key,time-prev.time,t);
      last[key]={time,sid};
    }
    function path(name,r,t){
      let p=paths[name];
      if(!p) p=paths[name]={x:0,y:0,distance:0,n:0,reversals:0};
      p.n++; p.distance+=Math.hypot(r.x,r.y);
      if(p.sid===r.sid && p.dx*r.x+p.dy*r.y<0)p.reversals++;
      p.dx=r.x; p.dy=r.y; p.sid=r.sid; p.x+=r.x; p.y+=r.y;
      const b=bin(t);
      b[name]=[p.x,p.y,(b[name]?.[2]||0)+1,(b[name]?.[3]||0)+Math.hypot(r.x,r.y)];
    }
    const tap=index(mac,1),enqueue=index(mac,2),sent=index(mac,3),received=index(win,5),
      pending=index(win,6),started=index(win,7);
    const a={}, b={}, c={}, group={}, raw={};
    function same(x,y){return x&&y&&x.x===y.x&&x.y===y.y&&((x.flags^y.flags)&24)===0;}
    function bridge(key,x,y,t,extra=0){
      if(!(x.flags&bits.sync)||!(y.flags&bits.sync)||x.u<=0||y.u<=0){
        q.unreliable++;return;
      }
      const d=y.u-x.u+extra,eps=x.eps+y.eps;
      if(key==='wire')add('err',eps,t);
      if(d<0||d>60e6){q.unreliable++;return;}
      if(d<=eps)q.uncertain++;
      add(key,d,t);
    }
    // Reconstruct only complete, contiguous move groups. Interleaved wheel/keys
    // and missing samples are not evidence of corrupted displacement.
    function checkGroup(r){
      if(!r.n || r.n>65536 || ((r.last-r.seq)>>>0)!==r.n-1)return false;
      let x=0,y=0,len=0,sx=0,sy=0,opposed=false;
      for(let j=0;j<r.n;j++){
        const v=pending(r.sid,(r.seq+j)>>>0,group);
        if(!v || v.flags&bits.button)return false;
        if(v.x*sx<0||v.y*sy<0)opposed=true;
        sx=v.x||sx;sy=v.y||sy;x+=v.x;y+=v.y;len+=Math.hypot(v.x,v.y);
      }
      if(r.flags&bits.rawMove){
        // The difference of two consecutive half-unit residuals is at most
        // one. Validate the output, but compare merge distance in raw units.
        const gain=r.aux/1e6;
        if(gain<0.25||gain>2)return false;
        if(Math.abs(x*gain-r.x)>1.000001||Math.abs(y*gain-r.y)>1.000001){q.mismatch++;return false;}
        q.scaledGroups++;
      }else if(x!==r.x||y!==r.y){q.mismatch++;return false;}
      q.checked++; q.pathBefore+=len; q.pathAfter+=Math.hypot(x,y);
      if(opposed)q.opposed++;
      return true;
    }
    function visit(r,f){
      const {stage:s,flags,sid,seq}=r, t=r.t-f.base, button=!!(flags&bits.button);
      const usable=!!(flags&bits.seq);
      if(s===11){
        q.helperBatches++;
        add('pipeToHelper',r.t-r.aux,t);
        add('helperQueue',r.x,t);
        add('desktop',r.y,t);
        add('preSend',r.seq,t);
        add('sendSpan',r.last,t);
        add('postSend',r.n,t);
        add('ackReturn',r.eps,t);
        gap('helperGap',r.t+r.x+r.seq,t,sid);
        return;
      }
      if(s===12){
        late.add(r.id);
        if(r.y>0)q.lateFailures++;
        return;
      }
      if(s===8 && (flags&bits.unconfirmed) && r.id)unconfirmed.add(r.id);
      if(s===1 && !button){
        if(r.aux>0 && r.aux<=r.t){
          add('tap',r.t-r.aux,t); gap('rawGap',r.aux,t,sid);
        }
        path('source',r,t);
      }
      if(s===9 && !button){gap('directGap',r.t,t,sid);path('physical',r,t);}
      if(s===2 && !button && r.id && same(tap(0,r.id,a),r))add('prepare',r.t-a.t,t);
      if(s===3 && !button){
        gap('outGap',r.t,t,sid); path('sent',r,t);
        if(usable&&same(enqueue(sid,seq,a),r))add('queue',r.t-a.t,t);
      }
      if(s===4 && !button && !(flags&bits.error) && r.aux>=0)add('send',r.aux,t);
      if(s===5 && !button){
        add('stateLock',r.id,t);
        q.wireMoves++;gap('inGap',r.t,t,sid);path('arrived',r,t);
        if(mac){
          if(usable && received(sid,seq,b) && same(sent(sid,seq,a),r) && !(a.flags&bits.error)){
            q.matched++;bridge('wire',a,r,t);
          }else q.unmatched++;
        }
      }
      if(s===6 && !button){
        add('queueLock',r.aux,t);
        q.queueMax=Math.max(q.queueMax,r.id);q.queueSamples++;q.queueSum+=r.id;
        if(usable && same(received(sid,seq,a),r))add('accept',r.t-a.t,t);
      }
      if((s===7||s===10) && !button){
        if(s===10)q.netZero++;
        q.groups++;q.inputs+=r.n;q.largestGroup=Math.max(q.largestGroup,r.n);
        const valid=usable&&checkGroup(r);
        if(!valid)q.unchecked++;
        if(s===7 && valid && pending(sid,seq,a))add('wait',r.t-a.t,t);
        if(r.n>1)bin(t).merge=(bin(t).merge||0)+1;
      }
      if(s!==8 || (flags&bits.error))return;
      if(button){
        q.clicks++;
        if(usable&&mac&&same(enqueue(sid,seq,a),r))bridge('click',a,r,t);
        return;
      }
      path('injected',r,t);gap('endGap',r.t,t,sid);
      if(r.aux>0)add('helper',r.aux,t);
      if(!usable || !same(started(sid,seq,b),r) || b.last!==r.last || b.n!==r.n)return;
      add('inject',r.t-b.t,t);
      if(received(sid,seq,a))add('local',r.t-a.t,t);
      if(!mac)return;
      // Trace the oldest original sample in a collapsed group only with a
      // positive local event ID and an exact match for the first wire move.
      const first=received(sid,seq,a);
      if(!first || !same(sent(sid,seq,b),first) || !same(enqueue(sid,seq,c),first) || !c.id || !same(tap(0,c.id,raw),c)
        || raw.aux<=0 || raw.aux>raw.t || raw.t>c.t){q.missingOrigin++;return;}
      bridge('total',raw,r,t,raw.t-raw.aux);
    }
    for(const f of Object.values(fs)){
      const r={};
      for(let i=0;i<f.size;i++){
        decode(f.v,i,r);
        if(r.stage<90)visit(r,f);
      }
    }
    q.lateBatches=late.size;
    for(const id of unconfirmed)if(!late.has(id))q.unconfirmedBatches++;
    if(q.lateBatches)warnings.push(q.lateBatches+' 批确认迟到，其中 '+q.lateFailures+' 批报告注入失败。');
    if(q.unconfirmedBatches)warnings.push(q.unconfirmedBatches+' 批截至采集结束未确认，无法据此确定输入是否执行。');
    for(const [t,d] of frame)add('frame',d,t);
    if(frame.length)q.frameFPS=frame.length*1e6/frame.reduce((sum,row)=>sum+row[1],0);
    for(const k of metrics){const h=distributions[k].summary();if(h)summary[k]=h;}
    if(q.invalid)warnings.push(q.invalid+' 个本机间隔无效，已排除。');
    if(q.unmatched)warnings.push(q.unmatched+' 个收到的移动无法唯一配对，请核对对局、启停时间和序号。不可据此认定丢包。');
    if(q.unreliable)warnings.push(q.unreliable+' 个跨端测量未同步、为负值或超出 60 秒，已排除。');
    if(q.uncertain)warnings.push(q.uncertain+' 个跨端估计在时钟误差窗以内，不足以区分细微差异。');
    if(q.missingOrigin)warnings.push(q.missingOrigin+' 个返回组无法回溯首条原始事件，未估算全程延迟。');
    if(q.unchecked)warnings.push(q.unchecked+' 个组未通过完整位移检查，其中可确认不一致 '+q.mismatch+' 个。');
    if(both && !summary.total)warnings.push('没有足够的原始事件映射与同步证据，无法计算全程延迟。');
    return {version:1,rows,duration,step,bins,summary,paths,q,warnings};
  }
  // Local-file inspector. Scanning by stage time avoids assuming that records
  // from the different producer threads are strictly ordered.
  function inspect(inputs,report,start,end,limit=256){
    const result=[];
    for(let k=0;k<inputs.length;k++){
      const data=inputs[k],v=new DataView(data.buffer,data.byteOffset,data.byteLength);
      const meta=report.rows[k], r={};let n=0;
      for(let i=0;i<meta.size;i++){
        const t=num64(v,i*64+32)-meta.base;
        if(t<start||t>end)continue;
        decode(v,i,r);
        if(r.stage>=90)continue;
        if(++n>limit)break;
        result.push({...r,elapsed:t,kind:meta.kind});
      }
    }
    return result.sort((a,b)=>a.elapsed-b.elapsed);
  }
  return {analyze,inspect,decode,stages,labels,bits};
}
if(typeof module!=='undefined')module.exports=mouseAnalysis();
