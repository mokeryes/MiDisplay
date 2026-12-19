'use strict';
const $=id=>document.getElementById(id), root=document.documentElement
const I=(name,size=18,weight=1.75)=>'<svg aria-hidden="true" viewBox="0 0 24 24" width="'+size+'" height="'+size+'" stroke="currentColor" stroke-width="'+weight+'" fill="none" stroke-linecap="round" stroke-linejoin="round">'+(icons[name]||icons.CircleHelp)+'</svg>'
const b=(action,content,cls='',label='',attrs='')=>`<button class="${cls}" data-act="${action}" ${label?'title="'+label+'" aria-label="'+label+'"':''} ${attrs}>${content}</button>`
const ic=(act,icon,title,cls='circle',size=18)=>b(act,I(icon,size),cls,title)
const pill=(act,title,icon='',cls='glass')=>b(act,(icon?I(icon,16):'')+title,'pill '+cls,title)
const flat=(act,title,icon='')=>b(act,(icon?I(icon,15):'')+title,'flat')
const card=(...parts)=>'<div class="card">'+parts.join('')+'</div>'
const section=(title,extra='')=>'<div class="section"><h2>'+title+'</h2>'+extra+'</div>'
const badge=(label,on=true)=>'<span class="badge"><i class="dot '+(!on?'off':'')+'"></i>'+label+'</span>'
const desc=(name,sub='')=>'<span class="grow"><strong>'+name+'</strong>'+(sub?'<small>'+sub+'</small>':'')+'</span>'
const row=(icon,title,sub='',right='',act='')=>{
 let r=(icon?'<span class="well">'+I(icon,19)+'</span>':'')+desc(title,sub)+right+(act?I('ChevronRight',16):'')
 return act?b(act,r,'row'):'<div class="row">'+r+'</div>'
}
const seg=(cmd,options,val,cls='')=>'<div class="seg '+cls+'">'+options.map((x,i)=>b(cmd+':'+i,x,i===val?'active':'','','aria-pressed="'+(i===val)+'"')).join('')+'</div>'
const toggle=(key,title)=>b('switch:'+key,'','switch',title,'role="switch" aria-checked="'+!!s[key]+'"')
const pref=(key,title,sub='',icon='')=>row(icon,title,sub,toggle(key,title))
const fold=(title,content)=>'<details><summary>'+title+'</summary>'+content+'</details>'
const pages={
 home:['LayoutGrid','桌面概览'],display:['Monitor','显示器控制'],layout:['PanelsTopLeft','排列与校准'],
 peer:['Laptop','设备与连接'],kvm:['Mouse','键鼠共享'],clip:['Clipboard','剪贴板共享'],files:['Folder','文件传输'],
 audio:['AudioLines','音频路由'],io:['SlidersVertical','输入与输出'],theme:['Palette','外观与主题'],
 general:['Settings','通用设置'],about:['Info','关于 MiDisplay']
}
const models=['Studio 24','Redmi G Pro 27U','Notebook Pro']
const short=['竖屏','主显示器','笔记本']
const initial=()=>({skin:"glass",mode:0,paired:true,forgot:false,firewall:false,btAccess:true,dry:false,studio:false,service:true,mutedOutputs:[false,false,false],win:false,screen:1,tab:0,linked:true,kvm:true,lock:false,share:true,auto:true,power:[true,true,true],
 bright:[50,72,80],vol:42,hardware:35,contrast:65,mic:63,pc:74,mac:55,source:[0,1,0],sync:false,picture:0,led:2,
 powercard:true,picturecard:true,mixer:true,deck:false,mute:false,micmute:false,view:0,output:0,send:[true,false],
 routes:[[true,true],[false,true],[false,false]],pending:true,serial:1,jobs:[{id:1,name:'Studio Assets.zip',paused:true,size:860,percent:46,folder:0,peer:'notebook',from:'Notebook Pro'}],autoEcho:true,media:true,
 hotkey:'⌃ ⌘ K',local:true,net:true,bluetooth:true,adb:true,dock:false,physical:true,autoStart:true,
 positions:[[9,8,16,74],[26,20,40,59],[67,41,23,38]],offset:0,folder:0,volumes:[42,30,45],more:false})
let s=initial(),page='home',back=[],forward=[],tray=false,pop='',modal=null,hTimer,nTimer,calStart=0,drag=null,record=false,updateTimer
const prefKey='md-proto7',savedFlags=['reduce','solid','win','mixer','powercard','picturecard','topology']
const validTheme=p=>['hybrid','glass'].includes(p?.skin)&&[0,1,2].includes(p.mode)
const currentTheme=()=>({skin:s.skin,mode:s.mode})
let previous=null,themeIssue='',storageLocked=false,themeTimer,themeSeq=0,waiting=null,fault=''
function savePreferences(){
 if(storageLocked)throw Error('记录版本过高')
 const flags=Object.fromEntries(savedFlags.map(k=>[k,!!s[k]]))
 localStorage.setItem(prefKey,JSON.stringify({...currentTheme(),...flags,tab:s.tab,view:s.view,version:1,previous}))
}
try{
 let p=JSON.parse(localStorage.getItem(prefKey)||'null')
 if(p?.version>1){storageLocked=true;throw Error()}
 if(p&&!validTheme(p)){themeIssue='原主题不可用，已回退';p={...p,...(validTheme(p.previous)?p.previous:currentTheme())}}
 if(!p)p={}
 previous=validTheme(p.previous)?p.previous:null
 for(let k of savedFlags)if(typeof p[k]==='boolean')s[k]=p[k]
 for(let k of ['tab','mode','view'])if([0,1,2].includes(p[k]))s[k]=p[k]
 if(p.skin==='hybrid')s.skin='hybrid'
 if(s.win)s.hotkey='Ctrl + Alt + K'
}catch{themeIssue='无法读取外观记录，使用内置默认'}
const system=matchMedia('(prefers-color-scheme:dark)')
const dark=()=>s.mode===2||(s.mode===0&&system.matches)
function appearance(){
 root.dataset.skin=s.skin
 root.dataset.dark=dark()
 root.classList.toggle('reduce',!!s.reduce);root.classList.toggle('solid',!!s.solid)
 // A redraw never writes settings.
}
function syncTheme(){
 appearance();bar()
 if(page==='theme'){
  for(let btn of document.querySelectorAll('.previews button'))btn.dataset.act=btn.dataset.act.slice(0,-1)+Number(dark())
  for(let el of document.querySelectorAll('#page [aria-pressed]')){
   let [type,id]=el.dataset.act.split(':')
   if(!['skin','mode'].includes(type))continue
   let selected=String(s[type])===id
   el.setAttribute('aria-pressed',selected)
   if(type==='skin')el.querySelector('.mark').innerHTML=selected?I('Check',15,2.6):''
   else el.classList.toggle('active',selected)
  }
  $('themeNote').textContent=themeIssue
  $('stopTheme').hidden=!waiting
 }
}
function cancelTheme(){
 clearTimeout(themeTimer);themeSeq++;waiting=null;themeIssue='已取消，保留原有外观';syncTheme()
}
function switchTheme(next){
 if(!validTheme(next))return
 clearTimeout(themeTimer)
 let seq=++themeSeq,old=currentTheme(),prior=previous
 if(next.mode===old.mode&&next.skin===old.skin&&!themeIssue&&!waiting)return
 waiting=next;themeIssue='正在准备…';syncTheme()
 function publish(){
  if(seq!==themeSeq)return
  if(drag||record||$('dialog').open||!$('cal').hidden||composing){
   themeIssue='当前操作结束后应用';syncTheme();themeTimer=setTimeout(publish,120);return
  }
  let failed=fault;fault='';waiting=null
  try{
   if(failed==='prepare')throw Error('模拟准备失败')
   Object.assign(s,next);appearance()
   if(failed==='commit')throw Error('模拟窗口确认超时')
   previous=old
   if(failed==='save')throw Error('模拟保存失败')
   savePreferences();themeIssue=''
  }catch{
   Object.assign(s,old);previous=prior
   themeIssue=({prepare:'主题准备失败',commit:'窗口确认超时'})[failed]||'主题设置未保存'
   themeIssue+='，已保留原外观。可重新点选'
  }
  syncTheme();toast(themeIssue||'已应用外观')
 }
 themeTimer=setTimeout(publish,220)
}
let composing=false
document.addEventListener('compositionstart',()=>composing=true)
document.addEventListener('compositionend',()=>composing=false)
function showPreview(id,night){
 let d=$('dialog'),name=id==='glass'?'Liquid Glass':'混合新拟态'
 modal=''
 d.innerHTML='<h2>'+name+' · 示例预览</h2><div class="demoSkin '+id+(night?' night':'')+'"><div><strong>主显示器</strong><p>'+I('Sun')+'　72%</p><span class="demoRail"></span></div></div><div class="between">'+flat('preview:'+id+':'+(night?0:1),night?'查看浅色':'查看深色')+'<div class="flex">'+flat('dismiss','关闭')+pill('use:'+id,'应用','','dark')+'</div></div>'
 if(!d.open)d.showModal()
 d.querySelector('[data-act^="preview"]').focus()
}
function clock(){if($('clock'))$('clock').textContent=new Date().toLocaleString('zh-CN',{month:'short',day:'numeric',hour:'2-digit',minute:'2-digit',hour12:false})}
function bar(){
 $('bar').innerHTML=b('home',I('Monitor',21,2)+'MiDisplay','brand','MiDisplay 桌面概览')+
 b('center','控制中心')+b('tray','快捷面板',tray?'on':'')+b('menu:overlay','浮层演示'+I('ChevronDown',12))+
 b('menu:scene','模拟场景'+I('ChevronDown',12),'optional')+
 '<span class="grow"></span><span class="proto">交互原型</span>'+
 b('menu:platform',s.win?'Windows':'macOS','hideNarrow','切换平台')+
 ic('mode:'+(dark()?1:2),dark()?'Sun':'Moon','切换深浅模式','',17)+
 ic('tray','MonitorDot','托盘 · 右击查看更多',tray?'on':'',19)+
 '<span id="clock"></span>'
 clock()
}
function nav(key){
 const [icon,label]=pages[key]
 return b('go:'+key,I(icon,18)+label+((key==='files'&&s.jobs.length)?'<span class="grow"></span>'+I(s.jobs.every(x=>x.paused)?'CirclePause':'ArrowDownToLine',14):''),'nav '+(page===key?'active':''),'',page===key?'aria-current="page"':'')
}
function side(){
 const lights='<div class="lights">'+['X','Minus','Maximize2'].map((i,k)=>b(['close','close','max'][k],I(i,9,2.4),'',['关闭窗口','最小化','缩放窗口'][k],'style="--dots:'+['#ff6059','#ffbd44','#29c840'][k]+'"')).join('')+'</div>'
 $('side').innerHTML='<div class="sidebarTop">'+(s.win?'<b style="padding-left:12px">MiDisplay</b>':lights)+ic('sidebar','PanelLeft','收起侧栏','',19)+'</div>'+
 nav('home')+[['屏幕管理','display','layout'],['多机协同','peer','kvm','clip','files'],['音频协同','audio','io']].map(([g,...ids])=>'<div class="navgroup">'+g+'</div>'+ids.map(nav).join('')).join('')+
 '<div class="grow"></div><div class="navfoot">'+nav('theme')+nav('general')+nav('about')+'</div>'
}
function tool(){
 const hidden=$('window').classList.contains('hideSide')
 $('tool').innerHTML=(hidden?ic('sidebar','PanelLeft','显示侧栏'):'')+
 '<div class="cluster">'+b('back',I('ChevronLeft',18),'','后退',back.length?'':'disabled')+b('forward',I('ChevronRight',18),'','前进',forward.length?'':'disabled')+'</div>'+
 '<h1>'+pages[page][1]+'</h1><div class="flex end">'+
 (['home','display'].includes(page)?pill('identify','识别屏幕','Scan')+pill('go:layout','排列与校准','PanelsTopLeft'):page==='layout'?pill('identify','识别屏幕','Scan')+pill('cal','开始校准','Ruler','dark'):ic('refresh','RefreshCw','刷新状态'))+
 ic('menu:more','Ellipsis','更多操作')+(s.win?ic('close','X','关闭窗口','circle hideNarrow'):'')+'</div>'
}
function machine(i,num=false){
 return '<span class="machine '+['portrait','wide','book'][i]+(s.power[i]?'':' off')+'"><span class="display"><span class="paper" data-paper="'+i+'" style="display:block;filter:brightness('+(0.43+s.bright[i]*.0082)+')">'+(num?'<span class="num">'+[2,1,3][i]+'</span>':'')+'</span></span><span class="stand"></span><span class="foot"></span></span>'
}
function minis(){if(s.builtinOnly)return row('Monitor','未检测到外接屏','可调节内置屏幕',flat('go:permissions','查看权限'));return '<div class="miniset">'+short.map((n,i)=>b('screen:'+i,machine(i)+'<b>'+n+'</b>',s.screen===i?'active':'',models[i])).join('')+'</div>'}
function value(k){return k==='bright'?s.bright[s.screen]:s[k]}
function muted(k){return k==='vol'?s.mute:k==='mic'?s.micmute:s[k+'mute']}
const label={bright:'亮度',vol:'主音量',hardware:'显示器音量',pc:'工作站音量',mac:'笔记本音量',mic:'麦克风增益',contrast:'对比度'}
function line(key,icon,editable=false){
 const v=value(key)
 return '<div class="line">'+(editable?ic('mute:'+key,muted(key)?(key==='mic'?'MicOff':'VolumeX'):icon,'静音或恢复'+label[key],'arrow',19):I(icon,19))+
 '<input type="range" aria-label="'+label[key]+'" data-key="'+key+'" min="'+(key==='bright'?1:0)+'" max="100" value="'+v+'" style="--v:'+v+'%" '+((key==='bright'&&!s.power[s.screen])?'disabled':'')+'><output data-value="'+key+'">'+(muted(key)?'静音':v+'%')+'</output></div>'
}
const quick=(i,title,sub,act,ext='')=>b(act,'<span class="well">'+I(i,19)+'</span>'+desc(title,sub)+ext+I('ChevronRight',15),'linkrow')
function peerName(){return s.studio?'Studio PC':'Notebook Pro'}
const peerId=()=>s.studio?'studio':'notebook'
const inputReady=()=>s.win?s.service:s.local
function releaseInput(){s.kvm=false;s.lock=false;escapes=[]}
function detach(){
 releaseInput();s.linked=false;s.paired=false;s.request=false;s.pending=false
 s.send[1]=false;s.remoteMic=null;s.routes.forEach(r=>r[1]=false)
 s.jobs.forEach(t=>{if(!t.verified)t.paused=true})
}
function approvePeer(studio){
 detach();s.studio=studio;s.linked=s.paired=true;s.forgot=false
 toast('已授权连接 '+peerName()+'，跨屏和远端收音保持关闭')
}
function accessRow(key,title){
 let ok=s[key]
 return row('ShieldCheck',title,ok?'模拟状态 · 已允许':'模拟状态 · 未允许',flat('access:'+key,ok?'撤销':'申请'))
}
function home(){
 const t=s.jobs[0]
 const summary=t?b('go:files','<span class="well">'+I('FileArchive')+'</span><span class="grow"><span class="between"><strong>'+t.name+'</strong><small data-pct>'+Math.floor(t.percent)+'%</small></span><span class="progress" style="display:block"><i data-progress style="width:'+t.percent+'%"></i></span><small data-speed style="margin-top:6px">'+taskSub(t)+'</small></span>'+I('ChevronRight',16),'row taskSummary','查看任务 '+t.name,'data-job="'+t.id+'"'):row('Folder','暂无传输任务','','','go:files')
 let scene='<div class="scene"><div class="devices">'+models.map((m,i)=>s.builtinOnly&&i!==2?'':b('openScreen:'+i,machine(i,true)+'<b>'+m+'</b><small>'+(s.power[i]?['24″ · 竖屏','27″ · 主显示器','14″ · 内置屏幕'][i]:'已断开')+'</small>','device','控制 '+m)).join('')+'</div></div>'
 return scene+'<div class="half homecards">'+
 card('<div class="between"><h2>设备状态</h2><small>'+short[s.screen]+'</small></div>',
 b('go:display',I('Sun')+'<span class="grow">屏幕亮度</span><strong data-reading="bright">'+(s.power[s.screen]?s.bright[s.screen]+'%':'已断开')+'</strong>'+I('ChevronRight',14),'overviewLink'),
 b('go:audio',I(s.mute?'VolumeX':'Volume2')+'<span class="grow">'+(s.dry?'无可用输出':outputs[s.output])+'</span><strong data-reading="vol">'+(s.dry?'—':s.mute?'已静音':s.vol+'%')+'</strong>'+I('ChevronRight',14),'overviewLink'))+
 card('<div class="between"><h2>多机协同</h2>'+badge(s.linked?'已连接':'未连接',s.linked)+'</div>',
 quick('Laptop',s.linked?peerName():'连接其他电脑',s.linked?'有线直连 · 2 ms':'搜索附近设备','go:peer'),
 '<div class="between" style="margin-top:8px">'+b('go:kvm',I('Mouse',15)+(s.kvm?'键鼠共享':'跨屏已关闭'),'text')+b('go:clip',I('Clipboard',15)+(s.share?'剪贴板共享':'共享已关闭'),'text')+'</div>')+
 '</div>'+section('文件传输',b('go:files','查看全部'+I('ChevronRight',14),'text'))+card(summary)
}
function task(limit=5){
 if(!s.jobs.length)return row('Folder','暂无传输任务','使用示例文件体验收发过程',flat('newTask','模拟传输'))
 return s.jobs.slice(0,limit).map(t=>{
  if(t.failed)return row('TriangleAlert','传输失败','目标空间不足 · 文件未保存',flat('retry:'+t.id,'重试')+ic('cancelTask:'+t.id,'X','关闭','arrow'))
  if(t.cancelling||t.checking)return row('FileArchive',t.name,taskSub(t))
  if(t.cancelled)return row('FileArchive',t.name,'已取消 · 未保存',ic('cancelTask:'+t.id,'X','关闭记录','arrow'))
  let done=t.verified
  return '<div class="row" data-job="'+t.id+'"><span class="well">'+I('FileArchive',20)+'</span><div class="grow"><div class="between"><div class="taskTitle">'+t.name+'</div><small data-pct>'+Math.floor(t.percent)+'%</small></div><div class="progress"><i data-progress style="width:'+t.percent+'%"></i></div><small data-speed style="margin-top:6px">'+taskSub(t)+'</small></div>'+
  (done?ic('locate:'+t.id,'FolderOpen','打开定位','taskControl',16):ic('pause:'+t.id,t.paused?'Play':'Pause',t.paused?'继续传输':'暂停传输','taskControl',15))+
  ic('cancelTask:'+t.id,'X',done?'关闭记录':'取消传输','taskControl',15)+'</div>'
 }).join('')
}
const folders=['下载','桌面','文稿']
function taskSub(t){if(t.cancelled)return '已取消 · 未保存'
 if(t.cancelling)return '正在取消…'
 if(t.failed)return '传输失败 · 文件未保存'
 if(t.checking)return '正在校验…'
 return (t.verified?'已校验 · 模拟保存到'+folders[t.folder]:t.paused?'已暂停 · 来自 '+t.from:'接收中 · 38 MB/s')+' · '+Math.floor(t.percent*t.size/100)+' / '+t.size+' MB'}
function displays(compact=false){
 let i=s.screen,source=['DP','HDMI 1','HDMI 2']
 let power=s.power[i]
 return '<div class="stack"><div>'+minis()+(compact?'':section(models[i],badge(power?'在线':'已断开',power)))+'</div>'+
 (!power?card(row('PowerOff','此屏幕已软断开','保留原有的桌面位置',flat('power:'+i,'恢复输出'))):
 (i===2?'':card('<div class="between"><h3>信号源</h3>'+b('switch:sync',I(s.sync?'Link':'Unlink',14)+'多屏同步'+(s.sync?' · 开':''),'text')+'</div><div style="margin-top:12px">'+seg('source',source,s.source[i],'inner')+'</div>',s.source[i]!==1?row('ArrowLeftRight','当前使用 '+source[s.source[i]],s.linked?'可通过对端切回':'单向切换',flat('source:1','切回本机')):''))+
 card(row('Sun',i===1?'背光亮度':'屏幕亮度',i===2?'内置显示器':s.alpha?'软件遮罩':'硬件控制','<span class="badge">'+(i===1?'Mini LED':i===0?'DDC/CI':'内置')+'</span>')+
 line('bright','SunDim')+(i!==2&&!s.mixer?line('hardware','Volume2',true):'')+
 (i===0?line('contrast','Contrast')+pref('alpha','强制软件遮罩'):'')+
 (s.picturecard&&i===1?fold('画面与控光',seg('picture',['标准','游戏','电影'],s.picture,'inner')+section('精密控光')+seg('led',['关','低','中','高'],s.led,'inner')):'')))+
 ((!compact||s.powercard)?card(...short.map((x,k)=>row('Monitor',x,'',b('power:'+k,'','switch','切换'+x+'电源','role="switch" aria-checked="'+s.power[k]+'"'))),!s.win&&(!compact||s.topology)?row('RefreshCw','重建显示拓扑','',flat('rebuild','重建')):''):'')+
 (compact?row('Settings','显示器详情','','','go:display'):card(
 row('ScanLine','识别此屏幕',models[i],flat('identify:'+i,'识别')),
 i===1?fold('无线连接与蓝牙',pref('adb','无线 ADB','192.168.1.32 · 模拟地址')+(s.btAccess?pref('bluetooth','蓝牙配对','设备 ID · MD-27'):row('ShieldCheck','蓝牙权限未允许','',flat('go:permissions','查看权限')))+row('Wifi','局域网设备','',flat('scan','扫描 IP'))):'',
 i!==2?fold('高级设置',row('Cable','输入端口学习','单向切换可能需要物理按键返回',flat('testPort','测试切换'))+row('Activity','硬件能力','DDC/CI · 硬件亮度',flat('probe','重新探测'))):''))+'</div>'
}
const devices=[{id:'portrait',anchor:0},{id:'mini-led',anchor:1},{id:'internal'}]
let sourceRequest=null
function requestSource(port,trial=false){
 const targets=devices.filter((d,k)=>k<2&&s.power[k]&&(k===s.screen||(!trial&&s.sync)))
 if(s.builtinOnly||!s.power[s.screen]||s.screen===2||!targets.length)return toast('目标不可用')
 sourceRequest={port,ids:targets.map(t=>t.id)}
 let names=targets.map(t=>models[devices.indexOf(t)]).join('、')
 if(trial||s.sync||(!s.linked&&targets.some(d=>d.anchor!==port))){
  return ask(trial?'单屏试切 HDMI 2':s.sync?'同步切换信号源？':'确认单向切换？',names+' · '+['DP','HDMI 1','HDMI 2'][port]+'<br>'+(trial?'仅测试此屏，不保存端口，不联动其他屏。':'')+'必要时请使用显示器物理按键切回。','确认切换','applySource')
 }
 applySource();render()
}
function applySource(){
 const req=sourceRequest;sourceRequest=null
 if(!req)return
 const results=req.ids.map(id=>{
  const i=devices.findIndex(d=>d.id===id)
  if(i<0||s.builtinOnly||!s.power[i])return '目标已失效'
  s.source[i]=req.port
  return short[i]+' → '+['DP','HDMI 1','HDMI 2'][req.port]
 })
 toast(results.join(' · '))
}
function layout(){
 return '<div class="canvas" id="canvas">'+s.positions.map(([x,y,w,h],i)=>s.builtinOnly&&i!==2?'':b('block:'+i,'<b>'+[2,1,3][i]+'</b>'+short[i],'block '+(s.screen===i?'active':'')+(s.power[i]?'':' sleep'),'拖动或按方向键调整 '+short[i],'data-block="'+i+'" style="left:'+x+'%;top:'+y+'%;width:'+w+'%;height:'+h+'%;background-image:var(--art'+(i+1)+')"')).join('')+'</div>'+
 '<div class="between"><small>拖动屏幕调整位置，也可选中后使用方向键微调。</small>'+flat('resetLayout','还原排列')+'</div>'+
 section('物理位置')+card(pref('physical','按物理尺寸跨屏','不同像素密度的屏幕间保持光标位置一致','MousePointer2'),row('Ruler','屏幕对角线',models[s.screen],flat('size',(s['size'+s.screen]||[24,27,14][s.screen])+' 英寸')),row('Scaling','实屏标尺校准','当前接缝偏移 '+s.offset+' mm',flat('cal','校准屏幕')))
}

function peer(){
 return (s.request?card(row('Laptop',(s.requestStudio?'Studio PC':'Notebook Pro')+' 请求连接','来自局域网',flat('reject','拒绝')+pill('accept','允许','','dark'))):'')+
 section('当前连接')+card(row('Laptop',peerName(),s.linked?'有线直连 · 2 ms · 1000 Hz':s.forgot?'未配对':'已信任 · 当前离线',flat('connection',s.linked?'断开':s.forgot?'请求配对':'重新连接')),
 s.linked&&!s.builtinOnly?row('Monitor','共享显示器',models[1],flat('relay',s.source[1]===1?'切换至对端':'切回本机')):'',row('PanelsTopLeft','屏幕排列与物理校准','','','go:layout'))+
 section('附近设备',flat('scan','扫描','RefreshCw'))+card(row('PcCase',s.studio?'Notebook Pro':'Studio PC','无线连接',flat('connect','连接')),row('Network','手动输入 IP','','','ip'))+
 section('已信任设备')+card(s.forgot?row('Info','暂无信任记录'):row('Laptop',peerName(),s.linked?'当前连接':'可重新连接',flat('forget','移除记录')),s.win?accessRow('firewall','防火墙协同端口'):'')
}
function kvm(){return section('跨屏控制')+card(
 pref('kvm','开启跨屏',s.linked?(s.lock?'光标已锁定':'沿校准后的屏幕边缘移动光标'):'等待对端连接','Mouse'),
 row('Lock','锁定当前屏','连续三次按 Esc 紧急收回',flat('lock',s.lock?'解锁跨屏':'锁定')),
 row('Keyboard','跨屏快捷键','点击录制，Esc 取消',flat('record',s.hotkey)+flat('resetKeys','恢复默认')),
 row('ArrowRightLeft','按键映射','Option → Win · Command → Alt'),pref('follow','切源自动跟随焦点'))+section('系统权限')+card(accessRow(s.win?'service':'local',s.win?'系统输入服务':'设备控制和数据访问'))}
function pending(){return s.pending?row('Files','待粘贴 · 1 个项目','Studio Assets.zip · 860 MB',flat('paste','粘贴')+ic('clear','X','清除索引','arrow',15)):''}
function clip(){return section('共享设置')+card(pref('share','剪贴板与文件共享','文字、图片、文件与文件夹共用同一个开关','Clipboard'),s.share?row('ArrowLeftRight','跨机粘贴','在目标电脑使用 '+(s.win?'Ctrl':'Command')+' + V，或在下方粘贴到默认文件夹'):'')+section('文件与文件夹')+card(s.share&&s.linked?pending():'',row('Folder','文件传输','接收目录、正在传输与已完成的任务','','go:files'))}
function files(){return section('文件传输',pill('newTask','模拟传输','Plus','dark'))+card(task(),s.share&&s.linked?pending():'')+
 section('接收设置')+card(row('Folder','接收文件夹','未识别落点时保存至此',flat('folder',folders[s.folder])),row('Clipboard','剪贴板与文件共享',s.share?'已开启':'已关闭','','go:clip'))+
 section('最近完成')+card(row('FileImage','桌面布局.png','4.8 MB · 来自 Notebook Pro',flat('locate','定位')))}
function coop(){return '<div class="stack">'+card(row('Laptop',peerName(),s.linked?'已连接 · 2 ms':'已断开',flat('go:peer','管理')),
 pref('kvm','开启跨屏','', 'Mouse'),s.kvm&&s.linked?row('Lock','锁定当前屏','',flat('lock',s.lock?'解锁':'锁定')):'',pref('share','剪贴板与文件共享','','Clipboard'))+
 card('<div class="between"><h3>文件传输</h3>'+b('go:files','全部'+I('ChevronRight',14),'text')+'</div>',task(),s.share&&s.linked?pending():'')+row('Keyboard','键鼠设置','','','go:kvm')+'</div>'}
const audioViews=['场景磁带','触点矩阵','监听转盘'],outputs=['无线耳机','桌面音箱','显示器'],hosts=['工作站','笔记本']
function routes(index){
 return '<div class="flex gap">'+hosts.map((h,i)=>b('route:'+index+':'+i,(s.routes[index][i]?I('Check',13):'')+h,'pill '+(s.routes[index][i]?'dark':'flat'),'接入'+h,'aria-pressed="'+s.routes[index][i]+'"')).join('')+'</div>'
}
function routing(){
 let i=s.output
 if(s.view===1)return '<div class="grid"><small>输出 / 音源</small><b>工作站</b><b>笔记本</b>'+outputs.map((name,k)=>'<span>'+name+'</span>'+hosts.map((h,j)=>b('route:'+k+':'+j,I(s.routes[k][j]?'Check':'Plus',17),s.routes[k][j]?'active':'',name+' · '+h,'aria-pressed="'+s.routes[k][j]+'"')).join('')).join('')+'</div>'
 if(s.view===2)return '<div class="stack">'+seg('output',outputs,i,'inner')+'<div class="flex" style="justify-content:center;gap:25px">'+ic('adjust:-1','Minus','音量减 1%')+'<div class="dial" tabindex="0" role="slider" aria-label="旋转调节或点击静音" aria-valuenow="'+s.vol+'" style="--v:'+s.vol+'%">'+(s.mute?'静音':s.vol+'%')+'</div>'+ic('adjust:1','Plus','音量加 1%')+'</div>'+routes(i)+'</div>'
 return outputs.map((name,k)=>row(['Headphones','Speaker','Monitor'][k],name,s.edit?'':hosts.filter((_,j)=>s.routes[k][j]).join(' + ')||'未接入',s.edit?routes(k):flat('output:'+k,s.output===k?'当前输出':'选择'))).join('')+'<div class="flex end">'+flat('switch:edit',s.edit?'完成编辑':'翻面编辑线路','FlipHorizontal')+'</div>'
}
function tone(k,n){return '<div role="slider" aria-label="'+n+'音量，横拖调整，单击静音" title="横向拖动调节，单击静音" tabindex="0" aria-valuenow="'+s[k]+'" data-tone="'+k+'" class="tone" style="--v:'+s[k]+'%"><strong>'+n+'</strong><small>'+(muted(k)?'静音':s[k]+'%')+'</small></div>'}
function audio(compact=false){
 if(compact&&!s.mixer)return card(row('AudioLines','音频路由已隐藏','',flat('switch:mixer','重新显示')),row('AudioLines','音频路由','','','go:audio'),row('Settings','输入与输出','','','go:io'))
 if(s.dry)return card(row('Headphones','无可用输入或输出','已停止发送，等待设备重新连接',flat('dry','模拟接入')))
 return '<div class="stack">'+card('<div class="between"><h3>'+outputs[s.output]+'</h3>'+badge(s.mute?'已静音':s.routes[s.output].some(Boolean)?'正在输出':'未接入',!s.mute&&s.routes[s.output].some(Boolean))+'</div>',line('vol','Volume2',true),'<small data-effective>有效输出 · '+(!s.mute&&s.routes[s.output].some(Boolean)?s.vol:0)+'%（模拟）</small>',
 compact?b('switch:deck',(s.deck?'收起':'展开')+'音频路由'+I(s.deck?'ChevronUp':'ChevronDown',14),'text'):'')+
 (!compact||s.deck?card(seg('view',audioViews,s.view,'inner'),'<div style="margin:14px 0">'+routing()+'</div>','<div class="flex wrap">'+tone('pc','工作站')+tone('mac',hosts[1])+'</div>'):'')+
 card('<div class="between"><h3>麦克风</h3>'+b('micChoice',(s.external?'USB 麦克风':'内置麦克风')+I('ChevronsUpDown',14),'text')+'</div>',line('mic','Mic',true),'<div class="between wrap"><small>发送至</small><div class="flex gap">'+hosts.map((h,k)=>b('send:'+(k?peerId():'local'),(s.send[k]?I('Check',13):'')+h,'pill '+(s.send[k]?'dark':'flat'),'发送至'+h,'aria-pressed="'+s.send[k]+'"')).join('')+'</div></div>')+
 (compact?row('SlidersVertical','输入与输出','','','go:io'):'')+'</div>'
}
function io(){if(s.dry)return audio();return section('音频设备')+card(row('Mic','输入设备','',flat('micChoice',s.external?'USB 麦克风':'内置麦克风')),row('Headphones','输出设备','',flat('outputs',outputs[s.output])),row('AudioLines','音频路由',audioViews[s.view],'','go:audio'))+
 section('输入与控制')+card(pref('autoEcho','自动回声消除',(s.autoEcho&&s.output===1&&!s.mute&&s.routes[1].some(Boolean)?'运行中':'未运行')),row('Radio','虚拟麦克风',s.driver?'已就绪':'未检测到驱动',flat('driver','重新检测')),pref('media','接管键盘音量键',s.win?'调节已接入音源的输出':'按住 Option 使用系统音量'),pref('mixer','在托盘显示音频路由','关闭后恢复显示器音量滑块'))}
function skinChoice(id,label){
 const selected=s.skin===id
 const miniature='<span aria-hidden="true" class="mini '+id+'Preview"><span>'+I('Sun',20)+'<i></i>'+I('Volume2',20)+'<i></i></span></span>'
 const name=id==='hybrid'?'Hybrid Neumorphism':'Liquid Glass'
 return b('skin:'+id,miniature+'<span class="between"><span class="skinName"><strong>'+label+'</strong><small>'+ (id==='hybrid'?name:'液态玻璃') +'</small></span><span class="mark">'+(selected?I('Check',15,2.6):'')+'</span></span>','skinChoice',label,'aria-pressed="'+selected+'"')
}
function theme(){
 return section('界面主题',flat('menu:fault','模拟异常'))+'<div class="skins">'+skinChoice('glass','Liquid Glass')+skinChoice('hybrid','混合新拟态')+'</div><div class="skins previews">'+['glass','hybrid'].map(k=>b('preview:'+k+':'+Number(dark()),I('Monitor',14)+'预览','text','预览'+(k==='glass'?' Liquid Glass':'混合新拟态'))).join('')+'</div><div class="between"><small id="themeNote" role="status">'+themeIssue+'</small><button id="stopTheme" data-act="cancelTheme" class="flat" '+(waiting?'':'hidden')+'>取消应用</button></div>'+section('外观模式')+card('<div class="preview">'+['跟随系统','浅色','深色'].map((n,i)=>b('mode:'+i,'<span class="sample '+['auto','','night'][i]+'"><i></i></span>'+n,s.mode===i?'active':'',n,'aria-pressed="'+(s.mode===i)+'"')).join('')+'</div>')+
 section('个性化')+card(pref('reduce','减少动态效果'),pref('solid','减少透明度'),pref('picturecard','显示画面与控光'),pref('powercard',s.win?'显示物理屏幕对应':'显示物理屏幕开关'),pref('mixer','显示音频路由'),...(!s.win?[pref('topology','显示拓扑重建')]:[]))+section('',flat('restoreTheme','恢复外观默认值'))
}
function general(){
 return seg('gen',['启动与行为','快捷键','系统权限'],s.gen||0)+section(['启动与行为','键盘与控制','权限状态'][s.gen||0])+
 (s.gen===1?card(row('Sun','亮度键控制目标','',flat('brightTarget',['跟随鼠标','当前选中',s.win?'全部同步':'固定主屏'][s.target||0])),s.win?row('Keyboard','亮度增加 / 减少','',flat('recordBright',s.winKeys||'录制快捷键')):pref('bkeys','接管亮度键 F1 / F2'),row('Mouse','跨屏快捷键',s.hotkey,'','go:kvm'),row('Volume2','键盘音量键',s.media?'已接管':'未接管','','go:io'),row('Power','长按减亮熄屏','在亮度 1 时重新长按减亮键 3 秒，按任一亮度键唤醒。')):
 s.gen===2?card(accessRow(s.win?'service':'local',s.win?'系统输入服务':'设备控制和数据访问'),s.win?accessRow('firewall','防火墙协同端口'):accessRow('net','本地网络'),accessRow('btAccess','蓝牙权限'),row('RefreshCw','权限状态','仅模拟，不修改系统',flat('recheck','重新检测'))):
 card(pref('autoStart','登录时自动启动','','Power'),s.win?'':pref('dock','在 Dock 中显示图标','','AppWindow'),row('Palette','外观与主题','','','go:theme')))
}
function about(){
 return '<div class="stack">'+seg('about',['软件更新','诊断与日志'],s.about||0)+(s.about?card(pref('logs','详细调试日志','使用示例数据，不收集真实日志'),row('FileText','诊断日志',s.wiped?'0 MB':'1.2 MB · 已脱敏',flat('export','导出')+flat('clearLogs','清空')),row('ClipboardList','兼容性报告','显示器与音频设备摘要',flat('report','查看'))):
 card('<div style="text-align:center;padding:38px 0">'+I('Monitor',58,1.4)+'<h1 style="font-size:30px;margin:12px">MiDisplay</h1><small>v2.8.0 · 双主题交互原型</small></div>',row('Download','软件更新',s.update||'模拟更新检查，不下载或安装软件',flat('update',s.update==='正在检查…'?'取消':'检查更新')),row('Info','关于此原型','所有设备、网络、权限、文件与音频操作均为本地模拟。','','help')))+'</div>'
}
const screens={home,display:displays,layout,peer,kvm,clip,files,audio,io,theme,general,about}
function panel(){
 $('tray').hidden=!tray;if(!tray){$('tray').innerHTML='';return}
 $('tray').innerHTML='<div class="between" style="margin:0 1px 15px"><h1>MiDisplay</h1><div class="cluster">'+ic('refresh','RefreshCw','刷新','',16)+ic('center','Settings','控制中心','',17)+'</div></div>'+
 seg('tab',['屏幕','协同','音频'].map((x,i)=>I(['Monitor','ArrowRightLeft','AudioLines'][i],16)+x),s.tab)+
 '<div style="margin-top:15px">'+[()=>displays(true),coop,()=>audio(true)][s.tab]()+'</div><div class="between" style="margin-top:12px">'+b('go:layout',I('PanelsTopLeft',15)+'排列与校准','text')+b('exit','退出 MiDisplay','text')+'</div>'
}
function render(){
 hosts[1]=peerName()
 let focus=document.activeElement, f=focus?.dataset.act, details=[...document.querySelectorAll('details')].filter(d=>d.open).map(d=>d.firstChild.textContent)
 const focusRegion=focus.closest('#side,#bar,#tool,#page,#tasks')
 let top=$('scroll').scrollTop,tt=$('tray').scrollTop, inTray=$('tray').contains(focus)
 appearance();bar();side();tool();$('page').innerHTML=screens[page]();panel();tasks()
 document.querySelectorAll('details').forEach(d=>d.open=details.includes(d.firstChild.textContent))
 $('scroll').scrollTop=top;$('tray').scrollTop=tt
 if(f&&document.activeElement===document.body)(inTray?$('tray'):focusRegion||document).querySelector('[data-act="'+f+'"]')?.focus({preventScroll:true})
}

function closePop(){$('pop').innerHTML='';pop=''}
function openMenu(type,anchor){
 if(pop===type){closePop();return}
 if(tray&&!anchor.closest('#tray')){tray=false;panel()}
 pop=type
 let item=(act,icon,title,check=false)=>b(act,I(icon,16)+title+'<span class="grow"></span>'+(check?I('Check',15):''))
 let prefs=[['picturecard','画面与控光'],['powercard',s.win?'物理屏幕对应':'屏幕开关'],['mixer','音频路由'],...(!s.win?[['topology','显示拓扑']]:[])]
 let tools=item('identify','Scan','识别全部屏幕')+item('cal','Ruler','实屏标尺校准')+item('hud:bright','Sun','亮度反馈')+item('hud:vol','Volume2','音量反馈')+item('bubble','FileArchive','文件传输浮窗')+item('edge','MousePointer2','跨屏边缘提示')+item('permissions','ShieldCheck','权限引导')
 let context=prefs.map(([k,n])=>item('switch:'+k,'SlidersHorizontal',n,s[k])).join('')+'<hr>'+(s.linked?item('switch:kvm','Mouse',s.kvm?'关闭跨屏':'恢复跨屏')+(s.kvm?item('lock','Lock',s.lock?'解锁跨屏':'锁定当前屏'):''):item('go:peer','Mouse','连接后开启跨屏'))+item('cal','Ruler','实屏标尺校准')+item('go:peer','Laptop','多机协同设置')+'<hr>'+item('refresh','RefreshCw','刷新')+item('center','Settings','控制中心')+item('exit','Power','退出 MiDisplay')
 let scene=item('builtin','Monitor',s.builtinOnly?'重新接入外屏':'拔出全部外屏')+item('dry','Headphones',s.dry?'恢复音频设备':'无音频设备')+item('connection','Laptop',s.linked?'断开对端':s.forgot?'请求配对':'重新连接')+item('request','Link','收到配对请求')+item('newTask','FolderInput','接收示例文件')+item('failure','TriangleAlert','传输失败')+item('disconnect','Headphones','耳机断开保护')+'<hr>'+item('reset','RotateCcw','重置模拟数据')
 let menus={finish:item('calEnd','Check','完成实屏校准'),fault:item('fault:prepare','TriangleAlert','下次准备失败')+item('fault:commit','TriangleAlert','下次窗口确认超时')+item('fault:save','TriangleAlert','下次保存失败')+item('fault:','Check','恢复正常'),overlay:tools,scene,context,more:destinations.map((v,i)=>item("go:"+v,["Power","Keyboard","ShieldCheck","Download","FileText"][i],["启动与行为","快捷键","系统权限","软件更新","诊断与日志"][i])).join("")+"<hr>"+item('tray','SlidersHorizontal','打开快捷面板')+item('go:theme','Palette','外观与主题')+item('max','Maximize','切换窗口大小')+item('menu:scene','Layers','模拟场景')+item('help','Info','原型使用说明'),target:short.map((m,i)=>item('screen:'+i,'Monitor',m,s.screen===i)).join(''),platform:item('platform:0','Laptop','macOS',!s.win)+item('platform:1','PcCase','Windows',s.win)}
 let rect=anchor.getBoundingClientRect(),el=$('pop');el.style.zIndex=type==='finish'?32:18;el.innerHTML=menus[type];el.style.left=Math.max(6,Math.min(innerWidth-el.offsetWidth-8,rect.left))+'px';el.style.top=Math.max(5,Math.min(innerHeight-el.offsetHeight-8,rect.bottom+7))+'px'
}
function toast(msg){clearTimeout(nTimer);$('notice').textContent=msg;nTimer=setTimeout(()=>$('notice').textContent='',2200)}
function hud(k,i){
 let h=$('hud');clearTimeout(hTimer);document.body.classList.remove('edge')
 h.className=k==='identify'?'identify':''
 h.innerHTML=k==='identify'?[0,1,2].filter(x=>(!s.builtinOnly||x===2)&&(i==null||x===i)).map(x=>'<div style="text-align:center">'+machine(x,true)+'<h3 style="margin-top:12px">'+short[x]+'</h3></div>').join(''):
 k==='edge'?'<div class="flex">'+I('MousePointer2')+'跨屏已激活 · Notebook Pro</div>':
 '<div class="between">'+I(k==='bright'?'Sun':muted(k)?'VolumeX':'Volume2')+'<b>'+label[k]+'</b>'+(muted(k)?'静音':value(k)+'%')+'</div><div class="progress"><i style="width:'+value(k)+'%"></i></div>'
 if(k==='edge')document.body.classList.add('edge')
 hTimer=setTimeout(()=>{h.innerHTML='';document.body.classList.remove('edge')},1800)
}
function tasks(){$('tasks').innerHTML=s.bubble?(s.jobs.length?task(3):'<p>暂无传输任务</p>')+'<div class="between"><button class="text" data-act="go:files">查看全部传输 ('+s.jobs.length+')</button>'+b('hideTasks','收起','text')+'</div>':''}
function ask(title,info,yes='完成',action='',input=false){
 let d=$('dialog');modal=action
 d.innerHTML='<h2>'+title+'</h2><p>'+info+'</p>'+(input?'<input type="text" autocomplete="off" id="draft" aria-label="'+title+'">':'')+'<div class="flex end">'+(action?flat('dismiss','取消'):'')+pill('confirm',yes,'','dark')+'</div>'
 d.showModal();$('draft')?.focus()
}
const destinations=['startup','keys','permissions','updates','logs']
function locationKey(){
 return page==='general'?destinations[s.gen||0]:page==='about'?destinations[3+(s.about||0)]:page
}
function historyEntry(){return {key:locationKey(),screen:devices[s.screen].id,top:$('scroll').scrollTop}}
function go(k,history=true){
 const entry=typeof k==='object'?k:null
 if(entry)k=entry.key
 if(k==='general')k=destinations[s.gen||0]
 if(k==='about')k=destinations[3+(s.about||0)]
 if(history&&locationKey()!==k){back.push(historyEntry());forward=[]}
 if(entry&&!s.builtinOnly){let i=devices.findIndex(d=>d.id===entry.screen);if(i>=0)s.screen=i}
 const idx=destinations.indexOf(k)
 if(idx>=0&&idx<3){s.gen=idx;k='general'}
 if(idx>=3){s.about=idx-3;k='about'}
 page=k;$('window').hidden=false;tray=false;s.bubble=false
 $('scroll').scrollTop=0
 if(innerWidth<=830)$('window').classList.add('hideSide')
 render()
 $('scroll').scrollTop=entry?.top||0
 $('tool').querySelector('h1').tabIndex=-1;$('tool').querySelector('h1').focus({preventScroll:true})
}
function setValue(k,v,feedback=true){
 let val=Math.min(100,Math.max(k==='bright'?1:0,Math.round(v)))
 if(k==='bright'){document.querySelectorAll('[data-reading="bright"]').forEach(n=>n.textContent=val+'%');s.bright[s.screen]=val;document.querySelectorAll('[data-paper="'+s.screen+'"]').forEach(p=>p.style.filter='brightness('+(.43+val*.0082)+')')}
 else s[k]=val
 if(k==='vol')document.querySelectorAll('[data-effective]').forEach(el=>el.textContent='有效输出 · '+(s.routes[s.output].some(Boolean)?val:0)+'%（模拟）')
 if(k==='vol')document.querySelectorAll('[data-reading="vol"]').forEach(n=>n.textContent=val+'%')
 if(k==='vol'){
  s.volumes[s.output]=val;s.mute=s.mutedOutputs[s.output]=false
  document.querySelectorAll('.dial').forEach(d=>{d.style.setProperty('--v',val+'%');d.setAttribute('aria-valuenow',val);d.textContent=val+'%'})
 }
 document.querySelectorAll('[data-key="'+k+'"]').forEach(el=>{el.value=val;el.style.setProperty('--v',val+'%')})
 document.querySelectorAll('[data-value="'+k+'"]').forEach(el=>el.textContent=muted(k)?'静音':val+'%')
 if(feedback&&['bright','vol','hardware'].includes(k))hud(k)
}
function beginCal(){
 if(s.builtinOnly||s.power.filter(Boolean).length<2)return toast('至少需要两块活跃屏幕')
 tray=false;panel();bar();calStart=s.offset;$('window').inert=true;$('tasks').inert=true
 $('cal').hidden=false
 $('cal').innerHTML='<div class="ruler"></div><div class="seam"></div><div class="calnum" style="left:19%">2<small>竖屏</small></div><div class="calnum" style="left:70%">1<small>主显示器</small></div><div class="guide" style="left:0;width:44%;top:50%;"></div><div class="guide" id="guide" style="left:44%;right:0"></div><button class="carry" id="carry" aria-label="拖动接缝">'+I('GripVertical')+'</button><div class="section"><b>拖动接缝对齐</b><span id="mm"></span>'+b('calReset','归零','pill')+b('calEnd','完成','pill')+'</div>'
 let active=[0,1,2].filter(i=>s.power[i]);$('cal').querySelectorAll('.calnum').forEach((el,k)=>{el.innerHTML=[2,1,3][active[k]]+'<small>'+short[active[k]]+'</small>'});calValue(s.offset);$('carry').focus()
}
function calValue(v){s.offset=Math.min(100,Math.max(-100,Math.round(v)));$('carry').style.top=$('guide').style.top=(50+s.offset*.3)+'%';$('mm').textContent=s.offset+' mm'}
function launchTask(failed=false){
 if(!s.linked||!s.share)return toast('请先连接对端并开启文件共享')
 if(s.jobs.length>=5)return toast('请先完成并关闭部分任务')
 let id=++s.serial;s.jobs.unshift({id,name:'Studio Assets ('+id+').zip',paused:failed,failed,size:860,percent:0,folder:s.folder,peer:peerId(),from:peerName()});s.bubble=true;s.pending=false
}
function act(command,el){
 let [a,x,y]=command.split(':'),i=Number(x),j=Number(y),job=s.jobs.find(v=>v.id===i)
 if(a==='menu'){openMenu(x,el);return}
 closePop()
 switch(a){
 case'home':return go('home')
 case'go':return go(x)
 case'center':return go(page)
 case'back':forward.push(historyEntry());return go(back.pop()||page,false)
 case'forward':back.push(historyEntry());return go(forward.pop()||page,false)
 case'max':resetWindow();$('window').classList.toggle('max');return
 case'close':$('window').hidden=true;tray=false;toast('点击顶部「控制中心」重新打开');break
 case'sidebar':$('window').classList.toggle('hideSide');tool();return
 case'tray':tray=!tray;s.bubble=false;break
 case'tab':s.tab=i;$('tray').scrollTop=0;break
 case'preview':return showPreview(x,!!j)
 case'use':$('dialog').close()
 case'skin':return switchTheme({...waiting||currentTheme(),skin:x})
 case'cancelTheme':return cancelTheme()
 case'fault':fault=x;themeIssue=x?'下一次切换将模拟异常':'已恢复正常';syncTheme();return
 case'mode':return switchTheme({...waiting||currentTheme(),mode:i})

 case'platform':s.win=!!i;if(!inputReady())releaseInput();s.customKey=null;s.hotkey=i?'Ctrl + Alt + K':'⌃ ⌘ K';toast('已切换到 '+(s.win?'Windows':'macOS')+' 模拟环境');break
 case'gen':return go(destinations[i])
 case'about':return go(destinations[3+i])
 case'view':case'picture':case'led':s[a]=i;break
 case'screen':s.screen=i;break
 case'openScreen':if(page!=='display'){back.push(historyEntry());forward=[]}s.screen=i;return go('display',false)
 case'block':s.screen=i;render();return
 case'switch':if(x==='kvm'&&!s.kvm&&(!s.linked||!inputReady()))return toast('请先连接对端并检查输入权限');s[x]=!s[x];if(x==='kvm'&&!s[x])s.lock=false;break
 case'mute':{let k=x==='vol'?'mute':x+'mute';s[k]=!s[k];if(x==='vol')s.mutedOutputs[s.output]=s.mute;if(x==='vol'||x==='hardware')hud(x);break}
 case'source':return requestSource(i)
 case'applySource':applySource();break
 case'builtin':s.builtinOnly=!s.builtinOnly;s.screen=s.builtinOnly?2:1;s.power=[!s.builtinOnly,!s.builtinOnly,true];sourceRequest=null;break
 case'dry':s.dry=!s.dry;s.send=[false,false];s.remoteMic=null;break
 case'relay':if(s.builtinOnly||!s.linked)return toast('对端或显示器不可用');s.source[1]=s.source[1]===1?2:1;toast(s.source[1]===1?'已切回本机':'已切换至笔记本');break
 case'power':if(s.power[i]&&s.power.filter(Boolean).length===1)return toast('至少保留一块开启的屏幕');s.power[i]=!s.power[i];break
 case'help':return ask('MiDisplay 交互原型','顶部菜单可以打开三页快捷面板、演示独立浮层和模拟设备变化。右击右上角的显示器图标打开托盘菜单。点击月亮切换外观。所有设备、权限与文件均为模拟数据。','知道了')
 case'identify':tray=false;hud('identify',x==null?null:i);break
 case'hud':hud(x);return
 case'edge':hud('edge');return
 case'bubble':tray=false;s.bubble=true;break
 case'hideTasks':s.bubble=false;break
 case'cal':return beginCal()
 case'calReset':calValue(0);return
 case'calEnd':$('window').inert=false;$('tasks').inert=false;$('cal').hidden=true;drag=null;toast('校准已完成 · '+s.offset+' mm');break
 case'resetLayout':s.positions=initial().positions;s.offset=0;break
 case'size':return ask('物理尺寸','输入屏幕对角线英寸数，例如 27。','应用','setSize',true)
 case'ip':return ask('连接其他电脑','输入模拟设备的 IPv4 地址。','连接','setIP',true)
 case'connect':return ask('请求切换配对？','断开当前会话，向 '+(s.studio?'Notebook Pro':'Studio PC')+' 请求授权。原任务暂停。','请求授权','request')
 case'access':return ask(s[x]?'撤销此项模拟许可？':'允许此项模拟请求？','仅更新原型的权限回报。取消将保持当前状态。',s[x]?'撤销':'允许','grant:'+x)
 case'grant':s[x]=!s[x];if(!inputReady())releaseInput();break
 case'recheck':toast('已重新读取模拟权限状态');break
 case'connection':
  if(s.linked)return ask('断开 '+peerName()+'？','将解除当前配对并尝试通知对端。本地保留信任记录，暂停相关任务。','断开','detach')
  if(s.forgot){s.requestStudio=s.studio;s.request=true;return go('peer')}
  return ask('重新连接 '+peerName()+'？','复用本地记录，模拟对端确认。不会自动恢复跨屏或远端收音。','模拟对端允许','reconnect')
 case'detach':detach();toast('已断开，本地记录已保留');break
 case'reconnect':if(!s.forgot)approvePeer(s.studio);break
 case'forget':return ask('移除 '+peerName()+' 的信任记录？','此操作将断开对端并移除模拟信任记录。','移除','unpair')
 case'unpair':detach();s.forgot=true;toast('已移除，重新配对需再次授权');break
 case'lock':if(!s.linked||!s.kvm)return toast('请先开启跨屏');s.lock=!s.lock;toast(s.lock?'已锁定当前屏':'已解锁');break
 case'request':s.requestStudio=!s.studio;s.request=true;return go('peer')
 case'accept':case'reject':
  if(!s.request)return
  s.request=false
  if(a==='accept')approvePeer(s.requestStudio)
  else toast('已拒绝请求')
  break
 case'record':case'recordBright':record=a;return ask('录制快捷键','请按下组合键，按 Esc 取消。','取消')
 case'resetKeys':s.customKey=null;s.hotkey=s.win?'Ctrl + Alt + K':'⌃ ⌘ K';break
 case'clear':s.pending=false;break
 case'pause':if((!s.linked||job?.peer!==peerId())&&job?.paused)return toast('请先连接对端');if(job)job.paused=!job.paused;break
 case'retry':if(!s.linked||job?.peer!==peerId())return toast('原任务主机不可用');if(job){job.failed=false;job.paused=false}break
 case'cancelTask':if(!job||job.checking||job.cancelling)return;if(job.verified||job.cancelled||job.failed){s.jobs=s.jobs.filter(v=>v!==job);break}return ask('取消文件传输？','将停止接收 '+job.name+'。其他任务不受影响。','取消传输','removeTask:'+i)
 case'removeTask':
  if(job&&!job.verified&&!job.checking&&!job.cancelled){
   job.cancelling=true
   setTimeout(()=>{if(!s.jobs.includes(job))return;job.cancelling=false;job.cancelled=true;job.paused=true;render()},500)
  }
  break
 case'paste':case'newTask':launchTask();tray=false;break
 case'failure':launchTask(true);break
 case'locate':return ask('文件位置',folders[job?.folder??s.folder]+' / '+(job?.name||'桌面布局.png')+'<br>这是模拟路径，没有写入本地文件。')
 case'folder':s.folder=(s.folder+1)%3;break
 case'route':if(j===1&&!s.linked)return toast('笔记本不在线');s.routes[i][j]=!s.routes[i][j];break
 case'send':
  if(s.dry)return
  if(x!=='local'&&(!s.linked||x!==peerId()))return toast('接收主机不可用')
  {let slot=x==='local'?0:1;s.send[slot]=!s.send[slot];s.remoteMic=s.send[1]?peerId():null}
  break
 case'outputs':i=(s.output+1)%outputs.length
 case'output':s.output=i;s.vol=s.volumes[i];s.mute=s.mutedOutputs[i];break
 case'adjust':setValue('vol',s.vol+i,false);break
 case'micChoice':s.external=!s.external;break
 case'disconnect':s.output=1;s.vol=s.volumes[1];s.mute=s.mutedOutputs[1]=true;toast('耳机已断开 · 已自动静音防外放');hud('vol');break
 case'driver':s.driver=true;toast('已检测到模拟驱动');break
 case'brightTarget':s.target=((s.target||0)+1)%3;break
 case'firewall':s.firewall=true;break
 case'permissions':return ask('系统权限引导','本地网络用于发现设备，蓝牙用于无线控屏，键鼠共享需要输入控制权限。原型仅模拟授权状态。','查看权限','openPerm')
 case'openPerm':return go('permissions')
 case'restoreTheme':return switchTheme({skin:'glass',mode:0})
 case'update':
  clearTimeout(updateTimer)
  if(s.update==='正在检查…'){s.update='检查已取消';break}
  s.update='正在检查…'
  updateTimer=setTimeout(()=>{
   s.update='发现模拟更新 · 等待确认'
   if(page!=='about'||s.about===1||$('dialog').open||!$('cal').hidden){s.update='检查已取消';return}
   ask('模拟更新检查','可演练校验失败，不下载或安装任何文件。','模拟校验失败','updateFailed')
   render()
  },850);break
 case'updateFailed':s.update='模拟校验失败 · 已停止安装';break
 case'report':return ask('兼容性报告','3 块屏幕 · 2 台外接显示器<br>DDC/CI 可用 · 模拟数据已脱敏')
 case'clearLogs':return ask('清空诊断日志？','清除模拟日志，设备配置不受影响。','清空','wiped')
 case'wiped':s.wiped=true;toast('已清空模拟日志');break
 case'testPort':return requestSource(2,true)
 case'scan':case'probe':case'rebuild':case'refresh':case'export':toast(({scan:'已发现 1 台模拟设备',probe:'硬件通道可用',rebuild:'已模拟重建显示拓扑',refresh:'已刷新 · 链路延迟 2 ms',export:'模拟导出完成，未写入文件'})[a]);return
 case'exit':return ask('退出模拟应用？','将恢复所有屏幕并收起窗口。点击顶部 MiDisplay 可再次打开。','退出','quit')
 case'quit':releaseInput();s.jobs.forEach(t=>t.paused=true);s.power=[!s.builtinOnly,!s.builtinOnly,true];tray=false;s.bubble=false;$('window').hidden=true;break
 case'reset':resetWindow();clearTimeout(themeTimer);themeSeq++;waiting=null;fault=themeIssue='';let keep={...currentTheme(),...Object.fromEntries(savedFlags.map(k=>[k,s[k]])),view:s.view,tab:s.tab};s={...initial(),...keep};if(s.win)s.hotkey='Ctrl + Alt + K';back=[];forward=[];clearTimeout(updateTimer);return go('home',false)
 case'dismiss':$('dialog').close();return
 case'confirm':{let cmd=modal, v=$('draft')?.value.trim()
 if(cmd==='setSize'){if(!(Number(v)>=5&&Number(v)<=120))return $('dialog').querySelector('p').textContent='请输入 5 到 120 之间的英寸数。';s['size'+s.screen]=Number(v);cmd=''}
 if(cmd==='setIP'){if(!v||v.split('.').length!==4||!v.split('.').every(n=>/^\d{1,3}$/.test(n)&&+n<=255))return $('dialog').querySelector('p').textContent='请输入有效的 IPv4 地址。';cmd='request'}
 $('dialog').close();if(cmd)return act(cmd,el);break}
 }
 if(['platform','view','tab'].includes(a)||a==='switch'&&savedFlags.includes(x)){
  try{savePreferences()}catch{toast('本次偏好仅在当前窗口生效')}
 }
 render()
}

document.addEventListener('click',e=>{
 const el=e.target.closest('[data-act]')
 if(el){if(e.ctrlKey&&!s.win&&el.dataset.act==='tray'){e.preventDefault();openMenu('context',el);return}act(el.dataset.act,el)}
})
document.addEventListener('pointerdown',e=>{
 const t=e.target
 if(!t.closest('#pop')&&!t.closest('[data-act^="menu:"]'))closePop()
 if(tray&&!t.closest('#tray,#pop,#bar,dialog,#tasks')){tray=false;panel();bar()}
 if(innerWidth<=830&&!$('window').classList.contains('hideSide')&&t.closest('#main')&&!t.closest('[data-act="sidebar"]')){$('window').classList.add('hideSide');tool()}
 const el=t.closest('[data-block],[data-tone],.dial,#carry')
 if(!el||e.button!==0)return
 const k=el.dataset.tone||'vol',i=+el.dataset.block
 drag={el,k,i,x:e.clientX,y:e.clientY,val:s[k],pos:s.positions[i]?.slice(),start:s.offset,moved:false}
 el.setPointerCapture(e.pointerId)
})
function moveBlock(d,x,y){
 let p=d.pos,a=s.positions[d.i],cv=$('canvas')
 a[0]=Math.max(0,Math.min(100-p[2],p[0]+x*100/cv.clientWidth))
 a[1]=Math.max(0,Math.min(100-p[3],p[1]+y*100/cv.clientHeight))
 if(d.snap!==false)for(let [k,o]of s.positions.entries())if(k!==d.i){
 for(let axis of [0,1])for(let end of [o[axis]+o[axis+2],o[axis]-p[axis+2]])if(Math.abs(a[axis]-end)<1.25&&end>=0&&end+p[axis+2]<=100)a[axis]=end
 }
 d.el.style.left=a[0]+'%';d.el.style.top=a[1]+'%'
}
function collide(i){
 const [x,y,w,h]=s.positions[i]
 return s.positions.some(([a,b,c,d],k)=>k!==i&&x<a+c-.1&&x+w>a+.1&&y<b+d-.1&&y+h>b+.1)
}
document.addEventListener('pointermove',e=>{
 if(!drag)return
 let d=drag,{el,k}=d,x=e.clientX-d.x,y=e.clientY-d.y
 if(d.pos){moveBlock(d,x,y);return}
 if(el.id==='carry'){calValue(d.start+y/(innerHeight*.003));return}
 if(!d.moved&&(el.matches('.dial')?Math.hypot(x,y):Math.abs(x))<4)return
 d.moved=true
 let rect=el.getBoundingClientRect(),val=d.val+x*100/rect.width
 if(el.matches('.dial'))val=((Math.atan2(e.clientX-rect.left-rect.width/2,rect.top+rect.height/2-e.clientY)+Math.PI*2)%(Math.PI*2))*50/Math.PI
 setValue(k,val,false);el.style.setProperty('--v',s[k]+'%');el.setAttribute('aria-valuenow',s[k]);(el.querySelector('small')||el).textContent=s[k]+'%'
})
function endDrag(cancel){
 if(!drag)return
 let d=drag;drag=null
 if(d.pos){
 if(cancel||collide(d.i)){s.positions[d.i]=d.pos;if(!cancel)toast('屏幕不能重叠，已恢复位置')}
 s.screen=d.i;render();$('page').querySelector('[data-block="'+d.i+'"]')?.focus({preventScroll:true});return
 }
 if(d.el.id==='carry'){if(cancel)calValue(d.start);return}
 if(!cancel&&!d.moved)act('mute:'+d.k)
 else render()
}
document.addEventListener('pointerup',()=>endDrag(false))
document.addEventListener('pointercancel',()=>endDrag(true))
window.addEventListener('blur',()=>{endDrag(true);escapes=[]})
document.addEventListener('input',e=>{if(e.target.dataset.key)setValue(e.target.dataset.key,+e.target.value)})
let wheel={time:-Infinity}
document.addEventListener('wheel',e=>{
 const el=e.target,k=el.dataset.key,now=performance.now()
 if(!e.deltaY||e.ctrlKey)return
 const eligible=k&&!['mic','vol'].includes(k)&&!el.disabled
 const id=eligible?[s.screen,k,el.closest('#tray')?'tray':locationKey(),e.shiftKey].join('/'):null
 if(now-wheel.time>180||wheel.id&&wheel.id!==id&&eligible)wheel={id,total:0}
 wheel.time=now
 if(!eligible||wheel.id!==id){wheel.id=null;return}
 e.preventDefault()
 if(drag||el.matches(':active')){wheel.total=0;return}
 const dy=e.deltaY*(e.deltaMode===1?100/3:e.deltaMode===2?100:1)
 if(Math.sign(wheel.total)!==Math.sign(dy))wheel.total=0
 wheel.total+=dy
 const ticks=Math.trunc(wheel.total/100)
 if(!ticks)return
 wheel.total-=ticks*100
 setValue(k,value(k)-ticks*(e.shiftKey?1:2))
},{passive:false})

document.addEventListener('contextmenu',e=>{
 if(!$('cal').hidden){
  e.preventDefault()
  openMenu('finish',$('carry'))
  return
 }
 let el=e.target.closest('[data-act="tray"],#tray,.brand')
 if(el){e.preventDefault();tray=false;panel();bar();openMenu('context',document.querySelector('[title^="托盘"]'))}
})
$('dialog').addEventListener('close',()=>{
 if($('dialog').open)return
 record=false;modal=null;sourceRequest=null
 if(s.update==='发现模拟更新 · 等待确认'){s.update='已取消 · 未安装';render()}
})
let escapes=[]
document.addEventListener('keydown',e=>{
 let k=e.key,t=e.target
 if(k==='Escape'&&e.repeat){e.preventDefault();return}
 if(k==='Escape'&&!e.repeat){
 if(!$('cal').hidden){e.preventDefault();endDrag(true);act('calEnd');return}
 if($('dialog').open||record||composing){escapes=[];return}
 if(s.kvm){ escapes=escapes.filter(time=>performance.now()-time<800);escapes.push(performance.now())
 if(escapes.length===3){releaseInput();endDrag(true);toast('已紧急收回键鼠，可从右键菜单恢复');render();return}}
 if($('dialog').open)return
 if(drag)endDrag(true);else if(pop)closePop();else if(tray){tray=false;panel();bar()}else if(s.bubble){s.bubble=false;tasks()}
 else if(s.win)$('window').hidden=true
 return
 }
 if(record){
 e.preventDefault()
 if(['Control','Alt','Shift','Meta'].includes(k))return
 if(!/^(?:[a-z0-9]|F\d{1,2})$/i.test(k)||(!e.ctrlKey&&!e.metaKey&&!e.altKey&&!/^F\d+$/.test(k))||k.toLowerCase()==='v')return $('dialog').querySelector('p').textContent='请换用其他组合键，保留系统粘贴操作。'
 if(record==='record')s.customKey=[e.ctrlKey,e.altKey,e.metaKey,e.shiftKey,k.toLowerCase()].join('|')
 s[record==='record'?'hotkey':'winKeys']=[e.ctrlKey&&'Ctrl',e.altKey&&'Alt',e.shiftKey&&'Shift',e.metaKey&&'Cmd',k.toUpperCase()].filter(Boolean).join(' + ');$('dialog').close();render();return
 }
 if((s.customKey?s.customKey===[e.ctrlKey,e.altKey,e.metaKey,e.shiftKey,k.toLowerCase()].join('|'):e.ctrlKey&&(e.metaKey||e.altKey)&&k.toLowerCase()==='k')&&!$('dialog').open&&$('cal').hidden){e.preventDefault();act(s.kvm?'lock':'switch:kvm');return}
 if(t.id==='draft'&&k==='Enter'){act('confirm');return}
 if($('dialog').open)return
 let step={ArrowRight:1,ArrowLeft:-1,ArrowUp:1,ArrowDown:-1}[k]
 if(t.dataset.block&&step){
 e.preventDefault();let i=+t.dataset.block,pos=s.positions[i].slice()
 moveBlock({i,pos,el:t,snap:false},k.includes('ArrowR')||k.includes('ArrowL')?step*5:0,k.includes('Up')||k.includes('Down')?-step*5:0)
 if(collide(i)){s.positions[i]=pos;moveBlock({i,pos,el:t,snap:false},0,0)}return
 }
 if(!$('cal').hidden&&step){e.preventDefault();return calValue(s.offset+step)}
 if(t.dataset.tone||t.matches('.dial')){
 let c=t.dataset.tone||'vol'
 if(step||k===' '||k==='Enter'){e.preventDefault();const container=t.closest("#tray,#page");if(step){setValue(c,value(c)+step,false);render()}else act('mute:'+c);container.querySelector(c==='vol'?'.dial':'[data-tone="'+c+'"]')?.focus({preventScroll:true})}
 }
})
setInterval(()=>{
 let changed=false
 for(let t of s.jobs){
 if(t.paused||t.failed||t.verified||t.cancelled||t.cancelling||t.checking||!s.linked||t.peer!==peerId())continue
 t.percent=Math.min(100,t.percent+38*.4*100/t.size)
 document.querySelectorAll('[data-job="'+t.id+'"]').forEach(el=>{
 el.querySelector('[data-progress]').style.width=t.percent+'%'
 el.querySelector('[data-pct]').textContent=Math.floor(t.percent)+'%'
 el.querySelector('[data-speed]').textContent=taskSub(t)
 })
 if(t.percent>=100){
  t.checking=true;changed=true
  setTimeout(()=>{if(!s.jobs.includes(t))return;t.checking=false;t.verified=true;s.repaint=true},1100)
 }
 }
 if(changed){s.bubble=true;s.repaint=true}
 if(s.repaint&&!drag&&!record&&!$('dialog').open&&$('cal').hidden&&!document.activeElement.matches('input')){s.repaint=false;render()}
},400)
setInterval(clock,15000)
system.addEventListener('change',()=>{appearance();bar()})
if(innerWidth<=830)$('window').classList.add('hideSide')
render()
// Keep window motion independent of the simulated controls.
let moving
function resetWindow(){
 const win=$('window');win.style.removeProperty('translate');moving=null;win.classList.remove('moving')
}
$('tool').addEventListener('pointerdown',e=>{
 if(e.target.closest('button')||innerWidth<831||$('window').classList.contains('max'))return
 let win=$('window'),r=win.getBoundingClientRect()
 moving={x:e.clientX-r.left,y:e.clientY-r.top,w:r.width,h:r.height}
 win.classList.add('moving');$('tool').setPointerCapture(e.pointerId)
})
$('tool').addEventListener('dblclick',e=>{if(!e.target.closest('button'))act('max')})
$('tool').addEventListener('lostpointercapture',()=>{moving=null;$('window').classList.remove('moving')})
window.addEventListener('resize',resetWindow)
document.addEventListener('pointermove',e=>{
 if(moving){
 const {w,h,x,y}=moving
 let left=Math.min(innerWidth-w,Math.max(0,e.clientX-x)),top=Math.min(innerHeight-h,Math.max(38,e.clientY-y))
 $('window').style.translate=(left-(innerWidth-w)/2)+'px '+(top-(innerHeight+38-h)/2)+'px'
 }
 if(s.skin==='hybrid'||s.reduce||drag||moving)return
 let node=e.target.closest('#side,.glass,.circle,.cluster,.seg,#tray,dialog,#pop')
 if(!node)return
 let r=node.getBoundingClientRect()
 node.style.setProperty('--mx',(e.clientX-r.left)+'px');node.style.setProperty('--my',(e.clientY-r.top)+'px')
})
document.addEventListener('pointerout',e=>{
 let node=e.target.closest('#side,.glass,.circle,.cluster,.seg,#tray,dialog,#pop')
 if(node&&!node.contains(e.relatedTarget)){node.style.removeProperty('--mx');node.style.removeProperty('--my')}
})
document.addEventListener('change',e=>{
 const k=e.target.dataset.key
 if(k==='vol')document.querySelectorAll('[data-act="mute:vol"]').forEach(el=>el.innerHTML=I('Volume2',19))
})

