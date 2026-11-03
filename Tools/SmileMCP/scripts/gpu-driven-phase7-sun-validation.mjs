import { mkdir, writeFile } from "node:fs/promises";
import path from "node:path";
import { fileURLToPath } from "node:url";
import { Client } from "@modelcontextprotocol/sdk/client/index.js";
import { StdioClientTransport } from "@modelcontextprotocol/sdk/client/stdio.js";
const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "../../..");
const out = path.join(root, "build/bin/Release/Captures/Validation/phase7-sun");
const client = new Client({name:"smile-phase7-sun",version:"1.0.0"});
const transport = new StdioClientTransport({command:process.execPath,
  args:[path.join(root,"Tools/SmileMCP/dist/index.js")],cwd:root,
  env:{...process.env,SMILE_ROOT:root},stderr:"pipe"});
function check(v,m){if(!v)throw new Error(m);}
async function call(name,args={}){
  const r=await client.callTool({name,arguments:args},undefined,{timeout:660000,maxTotalTimeout:660000});
  const b=r.content.find(p=>p.type==="text")?.text??"{}";
  if(r.isError)throw new Error(`${name}: ${b}`);return JSON.parse(b);
}
async function close(){const s=await call("smile_editor_status",{timeoutSeconds:1});
  if(s.connected)await call("smile_close_editor",{timeoutSeconds:120});}
const scenes=[{key:"emerald",bookmark:0,path:"Assets/Scenes/EmeraldSquare_v4_1/EmeraldSquare_Day.sscene"}];
if(process.argv.includes("--1m"))scenes.push({key:"synthetic_1M",bookmark:1,path:"build/Tests/SyntheticScenes/Synthetic_1M.sscene"});
const isolated=!process.argv.includes("--full-lighting");
const report={schema:2,lighting:isolated?"csm-isolated":"full",startedAt:new Date().toISOString(),scenes:[]};
try{
  await client.connect(transport);await close();
  for(const scene of scenes){
    const r={...scene,cases:[],captures:[]};report.scenes.push(r);
    await call("smile_run_editor",{configuration:"Release",scenePath:scene.path,waitUntilReady:true,startupTimeoutSeconds:300});
    let classicCasters;
    for(const [label,enabled,cache,sun] of [
      ["off_a",false,false,true],["on",true,false,true],["off_b",false,false,true],
      ["on_cached",true,true,true],["sun_off",true,true,false]]){
      const cfg=await call("smile_profile_configure",{preset:"controlled_native",bookmarkSlot:scene.bookmark,
        timeOfDayHours:16,backgroundThrottle:false,bindlessMaterials:true,bindlessTransforms:true,
        gpuIndirectMainView:true,gpuCulling:true,gpuIndirectSun:enabled,
        sunShadows:sun,shadowCascadeCache:cache,...(isolated?{restirDI:false}:{})});
      check(cfg.settings.gpuIndirectSun===enabled,`${label}: toggle refused`);
      check(cfg.settings.sunShadows===sun&&cfg.settings.shadowCascadeCache===cache,`${label}: prerequisites differ`);
      if(isolated){
        check(cfg.settings.restirDI===false,`${label}: raster-direct isolation refused`);
        const gi=await call("smile_gi_configure",{ddgiEnabled:false,indirectPrimary:"off"});
        check(!gi.ddgi.enabled&&gi.policy.primary.effective==="off",`${label}: indirect lighting still active`);
      }
      if(sun){
        const p=await call("smile_profile_gpu",{warmupSeconds:4,samples:16,intervalMs:200,includeSamples:true});
        r.cases.push({label,profile:p});
        if(label==="off_a")classicCasters=p.samples[0].cpu.sunIndirect.cpuListItems;
        for(const sample of p.samples){
          const x=sample.cpu.sunIndirect;
          check(x.active===enabled,`${label}: active differs`);
          if(enabled)check(x.lastReason===0&&x.validViews>=4&&x.gpuReason===0,`${label}: invalid stream ${JSON.stringify(x)}`);
          if(enabled){
            check(x.fullListBuilds===0&&x.fullListItems===0,`${label}: rebuilt full CPU caster list`);
            check(x.staticCandidates+x.dynamicCandidates>0,`${label}: no migrated casters`);
            check(x.cpuListItems<classicCasters,`${label}: CPU list still includes migrated objects`);
            check(x.cpuListItems+x.staticCandidates+x.dynamicCandidates===classicCasters,
              `${label}: CPU/GPU partition differs from classic caster membership`);
          }else check(x.fullListBuilds===1&&x.fullListItems===x.cpuListItems&&x.cpuListItems===classicCasters,
            `${label}: classic list not built or membership changed`);
          const s=sample.cpu.passes.find(q=>q.key==="sunShadows");
          if(!cache)check(enabled?s.indirectCalls>0:s.indirectCalls===0,`${label}: wrong submission path`);
          if(cache)check(x.staticRefreshMask===0&&s.indirectCalls===0,`${label}: static cache woke up`);
        }
        if(cache)check(new Set(p.samples.map(s=>s.cpu.sunIndirect.chainsRecorded)).size===1,"cached chain still dispatches");
      }
      const cap=await call("smile_capture_frame",{bookmarkSlot:scene.bookmark,warmupFrames:64,preset:"scientific",
        resetHistory:true,pinTimeOfDay:true,timeOfDayHours:16,timeoutSeconds:600,includeImage:false});
      check(cap.manifest.gpuIndirectSun===(enabled&&sun),`${label}: capture arm differs`);
      check(cap.manifest.useSunShadows===sun,`${label}: CSM state differs`);
      if(isolated)check(!cap.manifest.useGI&&cap.manifest.indirectPrimaryEffective==="off"&&
        cap.manifest.restirDI===false,`${label}: lighting changed during capture`);
      r.captures.push({label,pngPath:cap.pngPath,manifestPath:cap.manifestPath});
    }
    const logs=await call("smile_get_latest_logs",{sessions:1,tailLines:1000});
    const session=logs.sessions?.[0];
    check(session&&Array.isArray(session.lines)&&session.lines.length>0,`${scene.key}: editor log missing`);
    const bad=session.lines.filter(l=>/D3D12.*ERROR|DXGI_ERROR|DEVICE_REMOVED|\[ERR\s*\]/i.test(l));
    r.logs={path:session.path,linesChecked:session.lines.length,errors:bad};
    check(bad.length===0,`${scene.key}: ${bad.join(" | ")}`);
    console.log(`[phase7-sun] ${scene.key}: submission, cache and CSM state passed; pixel comparison pending`);
    await close();
  }
  report.passed=true;
}catch(e){report.passed=false;report.error=e.stack??String(e);console.error(report.error);process.exitCode=1;
}finally{
  try{await close();}catch{}
  report.finishedAt=new Date().toISOString();await mkdir(out,{recursive:true});
  const stamp=new Date().toISOString().replaceAll(":","-").replaceAll(".","-");
  const dest=path.join(out,`phase7-sun-${stamp}.json`);
  await writeFile(dest,JSON.stringify(report,null,2),"utf8");console.log(dest);await client.close();
}
