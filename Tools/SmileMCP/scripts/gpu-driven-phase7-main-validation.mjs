import {mkdir,writeFile} from "node:fs/promises";
import path from "node:path";
import {fileURLToPath} from "node:url";
import {Client} from "@modelcontextprotocol/sdk/client/index.js";
import {StdioClientTransport} from "@modelcontextprotocol/sdk/client/stdio.js";

const root=path.resolve(path.dirname(fileURLToPath(import.meta.url)),"../../..");
const out=path.join(root,"build/bin/Release/Captures/Validation/phase7-main");
const client=new Client({name:"smile-phase7-main",version:"1.0.0"});
const transport=new StdioClientTransport({command:process.execPath,
  args:[path.join(root,"Tools/SmileMCP/dist/index.js")],cwd:root,
  env:{...process.env,SMILE_ROOT:root},stderr:"pipe"});
function check(v,m){if(!v)throw new Error(m);}
async function call(name,args={}){
  const r=await client.callTool({name,arguments:args},undefined,{timeout:660000,maxTotalTimeout:660000});
  const body=r.content.find(p=>p.type==="text")?.text??"{}";
  if(r.isError)throw new Error(`${name}: ${body}`);return JSON.parse(body);
}
async function close(){if((await call("smile_editor_status",{timeoutSeconds:1})).connected)
  await call("smile_close_editor",{timeoutSeconds:120});}
const scenes=[{key:"emerald",bookmark:0,path:"Assets/Scenes/EmeraldSquare_v4_1/EmeraldSquare_Day.sscene"}];
if(process.argv.includes("--1m"))scenes.push(
  {key:"synthetic_1M_inside",bookmark:1,path:"build/Tests/SyntheticScenes/Synthetic_1M.sscene"},
  {key:"synthetic_1M_all",bookmark:0,path:"build/Tests/SyntheticScenes/Synthetic_1M.sscene"});
const report={schema:1,lighting:"main-raster-isolated",startedAt:new Date().toISOString(),scenes:[]};
try{
  await client.connect(transport);await close();
  for(const scene of scenes){
    const result={...scene,cases:[],captures:[]};report.scenes.push(result);
    await call("smile_run_editor",{configuration:"Release",scenePath:scene.path,
      waitUntilReady:true,startupTimeoutSeconds:300});
    for(const [label,enabled,culling] of [
      ["off_a",false,false],["on",true,false],["off_b",false,false],["on_culled",true,true]]){
      const cfg=await call("smile_profile_configure",{preset:"controlled_native",bookmarkSlot:scene.bookmark,
        timeOfDayHours:16,backgroundThrottle:false,bindlessMaterials:true,bindlessTransforms:true,
        gpuIndirectMainView:enabled,gpuCulling:culling,gpuIndirectSun:false,gpuIndirectLocal:false,
        sunShadows:false,restirDI:false,frustumCulling:true,occlusionCulling:true});
      check(cfg.settings.gpuIndirectMainView===enabled&&cfg.settings.gpuCulling===culling,
        `${label}: requested main submission/culling refused`);
      check(!cfg.settings.sunShadows&&!cfg.settings.restirDI,`${label}: raster isolation refused`);
      const gi=await call("smile_gi_configure",{ddgiEnabled:false,indirectPrimary:"off"});
      check(!gi.ddgi.enabled&&gi.policy.primary.effective==="off",`${label}: indirect lighting active`);
      const profile=await call("smile_profile_gpu",{warmupSeconds:4,samples:16,intervalMs:200,includeSamples:true});
      result.cases.push({label,profile});
      check(profile.samples?.length===16,`${label}: samples missing`);
      for(const sample of profile.samples){
        const chain=sample.cpu.indirectMainView;
        check(sample.settings.gpuIndirectMainView===enabled&&sample.settings.gpuCulling===culling&&
          chain.active===enabled,`${label}: effective arm differs`);
        check(sample.cpu.objectConstantBytes===0&&sample.cpu.objectConstantBytesReserved===0,
          `${label}: ObjectCB returned`);
        for(const key of ["zPrepassOpaque","zPrepassMasked","gbuffer"]){
          const pass=sample.cpu.passes.find(p=>p.key===key);
          check(pass,`${label}: ${key} absent`);
          if(enabled)check(pass.draws===0&&pass.indirectCalls>0,`${label}: ${key} omitted or duplicated a raster class`);
          else check(pass.indirectCalls===0&&pass.draws>0,`${label}: CPU control did not draw ${key}`);
        }
        if(enabled)check(chain.countersValid&&chain.gpuStatus===1&&chain.gpuReason===0&&
          chain.lastReason===0&&chain.gpuCommands>0,`${label}: invalid GPU stream`);
        if(enabled&&!culling&&scene.key.startsWith("synthetic_1M"))
          check(chain.gpuCommands===1_000_000,`${label}: all 1M raster instances must be emitted exactly once`);
      }
      if(culling&&scene.key.endsWith("inside")){
        const c=profile.cpu.indirectMainView;
        check(c.frustumRejected.max+c.occlusionRejected.max>0&&c.gpuCommands.max<c.commands.max,
          `${label}: interior culling did not reduce the stream`);
      }
      const capture=await call("smile_capture_frame",{bookmarkSlot:scene.bookmark,warmupFrames:64,
        preset:"scientific",resetHistory:true,pinTimeOfDay:true,timeOfDayHours:16,
        timeoutSeconds:600,includeImage:false});
      const m=capture.manifest;
      check(m.gpuIndirectMainView===enabled&&m.gpuCulling===culling&&m.bindlessMaterials&&m.bindlessTransforms,
        `${label}: capture changed submission`);
      check(!m.useGI&&m.indirectPrimaryEffective==="off"&&!m.restirDI&&!m.useSunShadows,
        `${label}: capture changed raster isolation`);
      result.captures.push({label,pngPath:capture.pngPath,manifestPath:capture.manifestPath});
    }
    const logs=await call("smile_get_latest_logs",{sessions:1,tailLines:1000});
    const session=logs.sessions?.[0];
    check(session&&Array.isArray(session.lines)&&session.lines.length>0,"editor log missing");
    const errors=session.lines.filter(l=>/D3D12.*ERROR|DXGI_ERROR|DEVICE_REMOVED|\[ERR\s*\]/i.test(l));
    result.logs={path:session.path,linesChecked:session.lines.length,errors};
    check(errors.length===0,errors.join(" | "));
    console.log(`[phase7-main] ${scene.key}: three classes, culling and CPU return passed; pixels pending`);
    await close();
  }
  report.passed=true;
}catch(e){report.passed=false;report.error=e.stack??String(e);console.error(report.error);process.exitCode=1;
}finally{
  try{await close();}catch{}
  report.finishedAt=new Date().toISOString();await mkdir(out,{recursive:true});
  const stamp=new Date().toISOString().replaceAll(":","-").replaceAll(".","-");
  const dest=path.join(out,`phase7-main-${stamp}.json`);
  await writeFile(dest,JSON.stringify(report,null,2),"utf8");console.log(dest);await client.close();
}
