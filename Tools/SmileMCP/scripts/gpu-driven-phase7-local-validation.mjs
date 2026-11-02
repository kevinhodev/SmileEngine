import {copyFile,mkdir,readFile,writeFile} from "node:fs/promises";
import path from "node:path";
import {fileURLToPath} from "node:url";
import {Client} from "@modelcontextprotocol/sdk/client/index.js";
import {StdioClientTransport} from "@modelcontextprotocol/sdk/client/stdio.js";

const root=path.resolve(path.dirname(fileURLToPath(import.meta.url)),"../../..");
const out=path.join(root,"build/bin/Release/Captures/Validation/phase7-local");
const fixtureDir=path.join(root,"build/Tests/LocalShadowValidation");
const client=new Client({name:"smile-phase7-local",version:"1.0.0"});
const transport=new StdioClientTransport({command:process.execPath,args:[path.join(root,"Tools/SmileMCP/dist/index.js")],
  cwd:root,env:{...process.env,SMILE_ROOT:root},stderr:"pipe"});
function check(v,m){if(!v)throw new Error(m);}
async function call(name,args={}){
  const r=await client.callTool({name,arguments:args},undefined,{timeout:660000,maxTotalTimeout:660000});
  const text=r.content.find(x=>x.type==="text")?.text??"{}";
  if(r.isError)throw new Error(`${name}: ${text}`);return JSON.parse(text);
}
async function close(){if((await call("smile_editor_status",{timeoutSeconds:1})).connected)
  await call("smile_close_editor",{timeoutSeconds:120});}
async function audit(scene,arm){
  const logs=await call("smile_get_latest_logs",{sessions:1,tailLines:1000});
  const session=logs.sessions?.[0];
  check(session&&Array.isArray(session.lines)&&session.lines.length>0,"editor log missing");
  const errors=session.lines.filter(s=>/D3D12.*ERROR|DXGI_ERROR|DEVICE_REMOVED|\[ERR\s*\]/i.test(s));
  (scene.logs??=[]).push({arm,path:session.path,linesChecked:session.lines.length,errors});
  check(errors.length===0,`${arm}: ${errors.join(" | ")}`);
}

// Private cooked bundle and authored light sidecar, using the production editor loader.
// No user scene or sidecar is modified. No binary layout is transcribed here.
async function fixture(key,castShadows){
  const source=path.join(root,`build/Tests/SyntheticScenes/Synthetic_${key}`);
  const dest=path.join(fixtureDir,`Local_${key}${castShadows?"":"_no_shadows"}`);
  await mkdir(fixtureDir,{recursive:true});
  for(const ext of [".smesh",".sscene",".cameras.json"])await copyFile(source+ext,dest+ext);
  const cams=JSON.parse(await readFile(dest+".cameras.json","utf8"));
  const camera=cams.slots.find(s=>s.index===1);check(camera,"fixture needs an internal bookmark");
  const x=camera.posX,y=camera.posY,z=camera.posZ;
  const common={color:[1,0.9,0.8],intensity:500,radius:30,enabled:true,castShadows,rtWeight:0};
  const lights=[{...common,name:"Local validation spot",type:"spot",position:[x-4,y+8,z+5],
    direction:[0,-0.8,0.6],innerConeDeg:30,outerConeDeg:60},
    {...common,name:"Local validation point",type:"point",position:[x+4,y+5,z+8]}];
  await writeFile(dest+".lights.json",JSON.stringify({version:1,lights},null,2),"utf8");
  return path.relative(root,dest+".sscene");
}
async function configure(enabled){
  const cfg=await call("smile_profile_configure",{preset:"controlled_native",bookmarkSlot:1,
    timeOfDayHours:22,backgroundThrottle:false,bindlessMaterials:true,bindlessTransforms:true,
    gpuIndirectMainView:true,gpuCulling:true,gpuIndirectSun:false,gpuIndirectLocal:enabled,
    sunShadows:false,restirDI:false});
  check(cfg.settings.gpuIndirectLocal===enabled&&cfg.settings.restirDI===false,"local/raster-direct settings refused");
  const gi=await call("smile_gi_configure",{ddgiEnabled:false,indirectPrimary:"off"});
  check(!gi.ddgi.enabled&&gi.policy.primary.effective==="off","indirect lighting not isolated");
}
async function capture(label,active){
  const cap=await call("smile_capture_frame",{bookmarkSlot:1,warmupFrames:64,preset:"scientific",
    resetHistory:true,pinTimeOfDay:true,timeOfDayHours:22,timeoutSeconds:600,includeImage:false});
  check(cap.manifest.gpuIndirectLocal===active&&cap.manifest.restirDI===false&&
    cap.manifest.useSunShadows===false&&!cap.manifest.useGI,"capture does not prove the local raster arm");
  return {label,pngPath:cap.pngPath,manifestPath:cap.manifestPath};
}
const report={schema:2,lighting:"local-raster-isolated",startedAt:new Date().toISOString(),scenes:[]};
try{
  await client.connect(transport);await close();
  for(const key of process.argv.includes("--1m")?["10k","1M"]:["10k"]){
    const scene={key:`local_${key}`,cases:[],captures:[]};report.scenes.push(scene);
    await call("smile_run_editor",{configuration:"Release",scenePath:await fixture(key,true),
      waitUntilReady:true,startupTimeoutSeconds:300});
    let classic;
    for(const [label,enabled] of [["off_a",false],["on",true],["off_b",false]]){
      await configure(enabled);
      const p=await call("smile_profile_gpu",{warmupSeconds:4,samples:16,intervalMs:200,includeSamples:true});
      scene.cases.push({label,profile:p});
      if(label==="off_a")classic=p.samples[0].cpu.localIndirect.cpuListItems;
      for(const sample of p.samples){
        const x=sample.cpu.localIndirect,s=sample.cpu.passes.find(q=>q.key==="localShadows");
        check(x.spotJobs===1&&x.cubeJobs===1,`${label}: fixture did not schedule both light types`);
        check(x.active===enabled,`${label}: effective arm differs`);
        if(enabled){
          check(x.viewsRecorded===7&&x.validViews>=7&&x.lastReason===0&&x.gpuReason===0&&s.indirectCalls>0,
            `${label}: invalid local streams ${JSON.stringify(x)}`);
          check(x.fullListBuilds===0&&x.fullListItems===0&&x.candidates>0&&
            x.cpuListItems+x.candidates===classic,`${label}: full scan or broken CPU/GPU partition`);
        }else check(x.fullListBuilds===1&&x.fullListItems===classic&&s.indirectCalls===0,`${label}: classic arm differs`);
      }
      scene.captures.push(await capture(label,enabled));
    }
    await audit(scene,"CPU/indirect");await close();
    await call("smile_run_editor",{configuration:"Release",scenePath:await fixture(key,false),
      waitUntilReady:true,startupTimeoutSeconds:300});
    await configure(true);
    const negative=await call("smile_profile_gpu",{warmupSeconds:4,samples:8,intervalMs:200,includeSamples:true});
    check(negative.samples.every(s=>!s.cpu.localIndirect.active&&s.cpu.localIndirect.viewsRecorded===0&&
      s.cpu.localIndirect.spotJobs===0&&s.cpu.localIndirect.cubeJobs===0),"castShadows:false still generates jobs");
    scene.cases.push({label:"no_shadows",profile:negative});
    scene.captures.push(await capture("no_shadows",false));
    await audit(scene,"castShadows:false");
    console.log(`[phase7-local] ${key}: streams/partition/negative jobs passed; pixel comparison pending`);
    await close();
  }
  report.passed=true;
}catch(e){report.passed=false;report.error=e.stack??String(e);console.error(report.error);process.exitCode=1;
}finally{
  try{await close();}catch{}
  report.finishedAt=new Date().toISOString();await mkdir(out,{recursive:true});
  const dest=path.join(out,`phase7-local-${new Date().toISOString().replaceAll(":","-").replaceAll(".","-")}.json`);
  await writeFile(dest,JSON.stringify(report,null,2),"utf8");console.log(dest);await client.close();
}
