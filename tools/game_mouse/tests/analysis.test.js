'use strict';
const test=require('node:test'),assert=require('node:assert/strict');
const {analyze,inspect}=require('../analysis.js');
const {sample,trace}=require('./fixture.js');
function single(x=4){
  return [trace([[1,0,2000,x,0,2,1,1700,17],[2,1,2100,x,0,3,1,2050,17],[3,1,2200,x],[4,1,2250,x,0,3,1,50]]),
          trace([[5,1,3000,x],[6,1,3100,x],[7,1,3200,x],[8,1,3400,x,0,3,1,90]])];
}
test('wire order, clock conversion, original tap to acknowledgement',()=>{
  for(const files of [single(),single().reverse()]){
    const r=analyze(files);
    assert.equal(r.summary.total.p50,1700);
    assert.equal(r.summary.wire.mean,800);
    assert.equal(r.summary.tap.max,300);
    assert.equal(r.summary.err.mean,500);
    assert.equal(r.summary.local.mean,400);
    assert.equal(r.summary.inject.mean,200);
    assert.equal(r.summary.send.mean,50);
    assert.equal(r.summary.wait.mean,100);
    assert.equal(r.summary.helper.mean,90);
    assert.equal(r.summary.prepare.mean,100);
    assert.equal(r.summary.accept.mean,100);
    assert.deepEqual(r.warnings,[]);
    const records=inspect(files,r,0,1500);
    assert.deepEqual(records.map(x=>x.stage),[1,2,3,4,5,6,7,8]);
    assert.equal(records[0].id,17);
  }
});
test('single-end and WM_INPUT gaps, overflow markers and stop gaps',()=>{
  const r=analyze([trace([[9,1,100,5,-8,0],[9,2,60100,-4,8,0],[92,0,90000,0,0,0,4]])]);
  assert.equal(r.paths.physical.x,1);assert.equal(r.paths.physical.reversals,1);
  assert.equal(r.summary.directGap.over50,1);assert.equal(r.rows[0].drops,4);
  assert.match(r.warnings.join(' '),/丢弃/);
  assert.equal(analyze([single()[0]]).summary.total,undefined);
  assert.equal(analyze([single()[1]]).summary.inject.max,200);
});
test('duplicates, unsynchronized clocks, failed injection and mismatched pairing',()=>{
  const [m,w]=single();
  const dup=Buffer.concat([m,m]);const r=analyze([dup,w]);
  assert.equal(r.q.matched,0);assert.equal(r.summary.total,undefined);
  assert.equal(analyze([m,single(2)[1]]).summary.total,undefined);
  for(let i=1;i<=4;i++)w.writeUInt16LE(1,64*i+6);
  const unsynced=analyze([m,w]);
  assert.equal(unsynced.summary.wire,undefined);
  assert.equal(unsynced.summary.total,undefined);
  assert.equal(unsynced.summary.inject.n,1);
  w.writeUInt16LE(5,64*4+6);
  assert.equal(analyze([m,w]).summary.inject,undefined);
});
test('sequence wrap and fully canceled groups stay distinct from missing movement',()=>{
  const rows=[[6,4294967295,1000,9],[6,0,1050,-4],[7,4294967295,1100,5,0,3,2],
    [8,4294967295,1200,5,0,3,2],[6,1,1300,6],[6,2,1400,-6],[10,1,1450,0,0,3,2]];
  const r=analyze([trace(rows)]);
  assert.equal(r.q.opposed,2);assert.equal(r.q.checked,2);assert.equal(r.q.netZero,1);
  assert.equal(r.q.pathBefore,25);assert.equal(r.q.pathAfter,5);assert.equal(r.paths.injected.n,1);
  const bad=analyze([trace(rows.slice(1))]);assert.equal(bad.q.unchecked,1);
  rows[0][3]=10;assert.equal(analyze([trace(rows)]).q.mismatch,1);
});
test('mouse buttons cannot pollute movement or distance',()=>{
  const a=trace([[2,10,1000,2,0,27]]),b=trace([[8,10,1900,2,0,27]]);
  const r=analyze([a,b]);assert.equal(r.summary.click.mean,900);
  assert.equal(r.paths.injected,undefined);assert.equal(r.q.groups,0);
});
test('rejects malformed files, duplicate host and frame CSV without an explicit common time origin',()=>{
  const [a,b]=single();
  assert.throws(()=>analyze([a.subarray(0,-1)]));
  assert.throws(()=>analyze([Buffer.alloc(64)]));
  assert.throws(()=>analyze([a,a]));
  assert.throws(()=>analyze([a,b],'fps,time\n10,12'));
  assert.throws(()=>analyze([a,b],'elapsed_ms,frame_ms\n10,16\n9,20'));
  const r=analyze([a,b],'elapsed_ms,frame_ms\n0,16\n16,17.25');
  assert.equal(r.summary.frame.p95,17250);
});
test('large traces preserve per-event counts with bounded chart size',()=>{
  const r=analyze(sample(100000));
  assert.equal(r.q.matched,100000);assert.equal(r.q.inputs,100000);
  assert.ok(r.q.netZero>0 && r.q.unchecked===0);
  assert.equal(r.summary.tap.max,13200);assert.ok(r.bins.length<=2400);
});
test('state lock, queue depth, velocity bins and input offset survive the shared wire format',()=>{
  const [mac,win]=single();
  win.writeUInt32LE(77,64+60);
  win.writeBigInt64LE(23n,128+48);
  win.writeUInt32LE(4,128+60);
  const r=analyze([mac,win]);
  assert.equal(r.q.queueMax,4);
  assert.equal(r.summary.stateLock.mean,77);
  assert.equal(r.summary.queueLock.mean,23);
  assert.equal(r.bins[0].source[3],4);
  assert.equal(r.summary.total.peakAt,1400);
});
test('negative clock estimates are excluded, not replaced by zero',()=>{
  const [mac,win]=single();
  win.writeBigInt64LE(1000n,64+40);
  const r=analyze([mac,win]);
  assert.equal(r.q.unreliable,1);
  assert.equal(r.summary.wire,undefined);
});
test('a missing send record must not make a full-chain sample',()=>{
  const [mac,win]=single();
  const r=analyze([Buffer.concat([mac.subarray(0,192),mac.subarray(256)]),win]);
  assert.equal(r.q.matched,0);
  assert.equal(r.summary.total,undefined);
});

test('raw moves compare in original units and allow fractional carry, not arbitrary changes',()=>{
  const rows=[[6,1,1000,1,0,35],[10,1,1100,0,0,35,1,250000],
              [6,2,1200,1,0,35],[7,2,1300,1,0,35,1,250000],[8,2,1500,1,0,35,1,120,4]];
  const r=analyze([trace(rows)]);
  assert.equal(r.q.scaledGroups,2);
  assert.equal(r.q.netZero,1);
  assert.equal(r.q.mismatch,0);
  assert.equal(r.paths.injected.x,1);
  rows[3][3]=4;
  assert.equal(analyze([trace(rows)]).q.mismatch,1);
});
test('one helper timing record, multiple S8 rows per batch and out-of-order late ACK',()=>{
  const f=trace([[7,2,1000,1],[8,2,1600,1,0,3,1,100,27],
      [11,60,2001200,40,10,0,10,2001000,27],
      [8,3,1800,1,0,71,1,0,28],[8,4,1800,1,0,71,1,0,28],
      [12,0,2002000,2,0,0,1,100,28],[8,5,2000,1,0,71,1,0,29]]);
  f.writeUInt32LE(200,64*3+16);
  f.writeUInt32LE(90,64*3+56);
  const r=analyze([f]),s=r.summary;
  assert.equal(r.rows[0].motion,5);
  assert.equal(r.q.helperBatches,1);
  assert.equal(r.q.lateBatches,1);
  assert.equal(r.q.unconfirmedBatches,1);
  assert.deepEqual([s.pipeToHelper,s.helperQueue,s.desktop,s.preSend,s.sendSpan,s.postSend,s.ackReturn].map(h=>h.mean),
    [200,40,10,60,200,10,90]);
});
