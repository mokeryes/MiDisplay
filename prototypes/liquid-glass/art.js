// Original folded-light studies. Render locally once; no remote images.
function artwork(mode,w,h) {
  const cv=document.createElement('canvas');cv.width=w;cv.height=h;
  const ctx=cv.getContext('2d'), buf=ctx.createImageData(w,h);
  const colors=[
    ['b2cae8','dce5ee','9ab5d9','557397','213f66','182f54','3e557b','a7bed8','f5f6fa'],
    ['b5bccf','e4eaf0','a6b9cd','60718a','37495f','141c2c','475673','b4c0d5','fefdfb'],
    ['9ec2dd','d7e6ec','8caecf','597398','354363','151c34','506383','bacde1','fffdfa'],
    ['cabed7','f2d9ca','d99fa2','957991','5a4f69','302f49','7c7491','e4cbd6','fff5eb']
  ][mode].map(c=>c.match(/../g).map(b=>parseInt(b,16)));
  let seed=1358,k=0;
  const {sin,cos,exp,pow}=Math;
  for(let j=0;j<h;j++) for(let i=0;i<w;i++){
    let x=i/w,y=j/h;
    if(mode===1){[x,y]=[1-y,x]}
    if(mode===2){x=1-x;y=y*.92}
    if(mode===3){x=1-x;y=1-y}
    let c=[0,0,0]
    function tint(n,a){a=Math.min(1,Math.max(0,a));for(let z=0;z<3;z++) c[z]+=(colors[n][z]-c[z])*a}
    tint(0,1);tint(1,.55+.4*cos(5*x+3*y));tint(2,y*.6);
    let t=x+(mode===0?0:.1), d=y-.06-.48*cos(t*3.4+.15)-.07*sin(t*6)
    function fold(p,n,m,a,b){
      const e=Math.max(p,0)
      tint(8,exp(-Math.abs(p)*9)*.4)
      if(p<0)return;
      tint(n,a);tint(m,(1-exp(-e*5))*b)
      tint(8,exp(-e*25)*.3+exp(-e*350)*.72)
    }
    fold(d,2,3,.7,.9)
    fold(y-.31+.28*cos(3.7*t+.4)+.07*sin(t*7),1,3,.76,.93)
    let arc=y-.73+.36*sin(3.95*t-1.86)+.14*t
    fold(arc+.25+.26*cos(t*3.1),3,1,.6,.92)
    fold(arc+.16+.12*cos(t*4.2),2,4,.94,1)
    fold(arc+.07,6,5,.82,1)
    fold(arc-.02-.16*t,7,3,.95,.92)
    fold(y-.44-.52*sin(t*2.85+.05)+t*.28,1,6,.98,1)
    fold(y-.55-.45*sin(t*3.35)+t*.13,3,5,.8,1)
    tint(8,Math.max(0,1-Math.hypot(x-.24,y-.22)*1.8)*.19)
    seed=seed*16807%2147483647;let grain=(seed/2147483647-.5)*(mode===0?4:3)
    for(let b of c)buf.data[k++]=b+grain
    buf.data[k++]=255
  }
  ctx.putImageData(buf,0,0)
  document.documentElement.style.setProperty('--art'+mode,'url('+cv.toDataURL('image/jpeg',.95)+')')
}
artwork(1,310,520);artwork(2,680,384);artwork(3,500,310)
requestAnimationFrame(()=>artwork(0,1600,1000))
