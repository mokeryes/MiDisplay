// node report.js -o output [mac.mgt] [win.mgt] [frames.csv] [--compare other.mgt ...]
'use strict';
const fs=require('node:fs'),path=require('node:path');
const api=require('./analysis.js');
function summarize(files){
  const csv=files.filter(f=>/\.csv$/i.test(f)),traces=files.filter(f=>/\.mgt$/i.test(f));
  if(csv.length>1 || traces.length<1 || traces.length>2 || files.length!==csv.length+traces.length)
    throw Error('每组需 1–2 份 .mgt 及最多一份帧时间 .csv');
  return api.analyze(traces.map(f=>fs.readFileSync(f)),csv.length?fs.readFileSync(csv[0],'utf8'):'');
}
function run(args){
  if(args[0]!=='-o'||!args[1]||args.length<3)
    throw Error('node report.js -o <output-directory> <files> [--compare <files>]');
  const [,dest,...files]=args;
  const cut=files.indexOf('--compare'), names={},results={};
  function load(key,list){
    names[key]=list.map(f=>path.basename(f)).join(' ＋ ');
    results[key]=summarize(list);
  }
  load('A',cut===-1?files:files.slice(0,cut));
  if(cut!==-1)load('B',files.slice(cut+1));
  const data=JSON.stringify({names,results}).replaceAll('<','\\u003c');
  const read=name=>fs.readFileSync(path.join(__dirname,name),'utf8');
  const html=read('viewer.html')
    .replace('<script src="analysis.js"></script>',()=>'<script>'+read('analysis.js')+'</script>')
    .replace('// PRELOAD',()=> 'const embedded='+data+';');
  const csv=['group,metric_us,n,mean,p50,p95,p99,p999,max,over_10_ms,over_50_ms,peak_elapsed_us'];
  for(const [key,r] of Object.entries(results)){
    for(const [name,v] of Object.entries(r.summary))
      csv.push([key,name,v.n,v.mean,v.p50,v.p95,v.p99,v.p999,v.max,v.over10,v.over50,v.peakAt].join(','));
    for(const warning of r.warnings)console.warn(key,warning);
  }
  fs.mkdirSync(dest,{recursive:true});
  for(const [name,body] of Object.entries({'report.html':html,'summary.json':data,'metrics.csv':csv.join('\n')+'\n'}))
    fs.writeFileSync(path.join(dest,name),body);
  console.log(path.resolve(dest,'report.html'));
}
if(require.main===module){
  try{run(process.argv.slice(2));}
  catch(e){console.error(e.message);process.exitCode=1;}
}
module.exports={run,summarize};
