// Run with Playwright and Chrome. Never open external URLs from a baseline.
const {chromium}=require("playwright");
const {pathToFileURL}=require("node:url");
const path=require("node:path");
const fs=require("node:fs");
const assert=require("node:assert/strict");
(async()=>{
 const browser=await chromium.launch({channel:"chrome",headless:true});
 const out=process.argv[2]||path.join(__dirname,"reference");
 fs.mkdirSync(out,{recursive:true});
 const errors=[];
 try {
  for(const os of ['mac','windows']){
   const p=await browser.newPage({viewport:{width:1280,height:870},deviceScaleFactor:1,reducedMotion:"reduce"});
   p.on("pageerror",e=>errors.push(e.message));
   await p.route(/^https?:/,r=>r.abort());
   const open=(file,tab="")=>p.goto(pathToFileURL(path.join(__dirname,"../prototypes",file+".html")).href+"?platform="+os+"#"+tab);
   const shot=async(name,selector)=>{
    await p.evaluate(()=>document.fonts.ready);
    await p.locator(selector).screenshot({path:path.join(out,name+".png"),animations:"disabled"});
   };
   if(os==="mac"){
    await open("quick-panel-v25");
    for(const [i,name] of ["screen","sync","matrix","dial"].entries()){
     await p.click(i===3?"#mode":"#t"+i);
     const {width,height}=await p.locator("main").boundingBox();
     assert.deepEqual([width,height],[388,620]);
     await shot("v25-"+name,"main");
    }
   }
   await open("control-center-v2","display");
   await shot(os+"-v2-display","#app");
   await open("control-center-themes","theme");
   for(const style of ["flat","soft"])for(const dark of [0,1]){
    await p.click('aside [data-go="theme"]');
    await p.click('[data-style="'+style+'"]');
    await p.click('[data-theme="'+dark+'"]');
    await p.click('aside [data-go="notice"]');
    await shot([os,style,dark?"dark":"light"].join("-"),"#app");
   }
   await p.close();
  }
  assert.deepEqual(errors,[]);
  console.log("14 references",browser.version());
 }finally{await browser.close()}
})().catch(e=>{console.error(e);process.exitCode=1});
