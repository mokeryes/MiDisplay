// Synthetic records only. Never attaches to an input device.
'use strict';
const fs=require('node:fs'),path=require('node:path');
function put(data,i,stage,seq,time,x=1,y=0,flags=3,n=1,aux=0,id=0,sid=42){
  const offset=i*64;
  data.writeUInt32LE(0x3154474d,offset);
  data.writeUInt16LE(stage,offset+4);data.writeUInt16LE(flags,offset+6);
  data.writeUInt32LE(sid,offset+8);data.writeUInt32LE(seq,offset+12);
  data.writeUInt32LE((seq+n-1)>>>0,offset+16);data.writeUInt32LE(n,offset+20);
  data.writeInt32LE(x,offset+24);data.writeInt32LE(y,offset+28);
  const mono=time+(stage>=5 && stage<=8 || stage===10 ? 2000000:0);
  data.writeBigUInt64LE(BigInt(mono),offset+32);
  data.writeBigInt64LE(BigInt(flags&2?time:0),offset+40);
  data.writeBigInt64LE(BigInt(aux),offset+48);data.writeUInt32LE(250,offset+56);
  data.writeUInt32LE(id,offset+60);
}
function trace(rows){
  const f=Buffer.alloc((rows.length+2)*64);
  put(f,0,90,0,1);rows.forEach((r,i)=>put(f,i+1,...r));put(f,rows.length+1,91,0,1);
  return f;
}
function sample(n=12000){
  const mac=Buffer.allocUnsafe((n*4+2)*64),win=Buffer.allocUnsafe(mac.length);
  let a=0,b=0,xs=0,ys=0,size=0,first=0;
  put(mac,a++,90,0,1);put(win,b++,90,0,1);
  for(let i=1;i<=n;i++){
    const t=10000000+i*1000;
    const x=i%101===11?1:i%101===12?-1:Math.round(Math.sin(i*.017)*5);
    const y=i%101===11||i%101===12?0:Math.round(Math.cos(i*.007)*3);
    const lag=200+i%35+Math.max(0,13000-Math.abs(i-2100)*350);
    const wire=1100+Math.round(220*Math.sin(i*.025))+Math.max(0,6500-Math.abs(i-5700)*400);
    const receive=t+lag+100+wire;
    put(mac,a++,1,0,t+lag,x,y,2,1,t,i);
    put(mac,a++,2,i,t+lag+50,x,y,3,1,t+lag+15,i);
    put(mac,a++,3,i,t+lag+100,x,y,3,1,0,i);
    put(mac,a++,4,i,t+lag+150,x,y,3,1,50,i);
    put(win,b++,5,i,receive,x,y);put(win,b++,6,i,receive+12,x,y);
    if(!size)first=i;
    xs+=x;ys+=y;size++;
    if(i!==n && (i%101===11 || (i%17===0&&i%101>12)))continue;
    if(!xs&&!ys&&size>1)put(win,b++,10,first,receive+44,xs,ys,3,size);
    else{
      put(win,b++,7,first,receive+44,xs,ys,3,size);
      put(win,b++,8,first,receive+300,xs,ys,3,size,135);
    }
    size=0;xs=0;ys=0;
  }
  put(mac,a++,91,0,1);put(win,b++,91,0,1);
  return [mac.subarray(0,a*64),win.subarray(0,b*64)];
}
if(require.main===module){
  const out=process.argv[2];fs.mkdirSync(out,{recursive:true});
  const [a,b]=sample(Number(process.argv[3]||12000));
  fs.writeFileSync(path.join(out,'mac-synthetic.mgt'),a);
  fs.writeFileSync(path.join(out,'win-synthetic.mgt'),b);
}
module.exports={trace,sample};
