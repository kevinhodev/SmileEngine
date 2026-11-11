// Sequential real-renderer workloads. Never edits scene files or editor sidecars.
import {spawn,execFileSync} from "node:child_process";
import {mkdir,readFile,writeFile,createWriteStream} from "node:fs";
import {promisify} from "node:util";
import path from "node:path";
import {fileURLToPath} from "node:url";
const read=promisify(readFile),make=promisify(mkdir),write=promisify(writeFile);
const root=path.resolve(path.dirname(fileURLToPath(import.meta.url)),"../../..");
const smoke=process.argv.includes("--smoke");
const cpuControl=process.argv.includes("--cpu-control");
const cacheOff=process.argv.includes("--cache-off");
const ddgiOff=process.argv.includes("--ddgi-terminator-off");
const nrdOff=process.argv.includes("--nrd-off");
const nrdProbe=process.argv.includes("--nrd-probe");
const functionalOnly=process.argv.includes("--functional-only");
if(functionalOnly&&(!cpuControl||!nrdProbe))throw new Error("--functional-only requires --cpu-control --nrd-probe");
if(smoke&&cpuControl)throw new Error("--smoke and --cpu-control are mutually exclusive");
if(cacheOff&&!cpuControl)throw new Error("--cache-off requires --cpu-control");
if(ddgiOff&&(!cpuControl||!cacheOff))throw new Error("--ddgi-terminator-off requires --cpu-control --cache-off");
if(nrdOff&&!ddgiOff)throw new Error("--nrd-off requires --ddgi-terminator-off");
if(nrdProbe&&(!cpuControl||cacheOff||ddgiOff||nrdOff))throw new Error("--nrd-probe requires unmodified --cpu-control lighting");
const option=process.argv.indexOf("--scene"),selection=option<0?null:process.argv[option+1];
const selectedScenes=[
  {key:"bistro",path:"Assets/Scenes/Bistro/BistroExterior.sscene"},
  {key:"emerald",path:"Assets/Scenes/EmeraldSquare_v4_1/EmeraldSquare_Day.sscene"},
].filter(s=>!selection||s.key===selection);
if(!selectedScenes.length)throw new Error("--scene must be bistro or emerald");
// Predeclared three independent four-capture blocks. Keep every outcome, including failures.
const scenes=cpuControl?selectedScenes.flatMap(s=>[0,1,2].map(repeat=>({...s,key:s.key+(nrdProbe?"_cpu_nrd_probe_":nrdOff?"_cpu_no_nrd_":ddgiOff?"_cpu_no_ddgi_":cacheOff?"_cpu_no_cache_":"_cpu_control_")+repeat,repeat}))):selectedScenes;
const active=execFileSync("powershell.exe",["-NoProfile","-Command",
  "@(Get-Process SmileEditor,SmileShadowWorkloadBenchmark -ErrorAction SilentlyContinue).Count"],{encoding:"utf8"}).trim();
if(active!=="0")throw new Error("An editor or shadow workload benchmark is running; preserve the user's session");
const git=(...args)=>execFileSync("git",args,{cwd:root,encoding:"utf8"}).trim();
if(!smoke&&git("status","--porcelain"))throw new Error("Clean tree required; --smoke is development-only");
const outputOption=process.argv.indexOf("--out-root");
if(outputOption>=0&&(!process.argv[outputOption+1]||process.argv[outputOption+1].startsWith("--")))
  throw new Error("--out-root requires a directory");
// An isolated checkout adds path depth. WIC's temporary PNG path must still fit on Windows.
const outputRoot=outputOption<0?path.join(root,"build/bin/Release/Captures/Validation/phase7-production"):
  path.resolve(process.argv[outputOption+1]);
const out=path.join(outputRoot,
  new Date().toISOString().replaceAll(":","-").replaceAll(".","-")+(functionalOnly?"-cpu-nrd-functional":smoke?"-smoke":nrdProbe?"-cpu-nrd-probe":nrdOff?"-cpu-no-nrd":ddgiOff?"-cpu-no-ddgi":cacheOff?"-cpu-no-cache":cpuControl?"-cpu-control":""));
await make(out,{recursive:true});
const report={schema:1,functionalOnly,timingsEligible:!functionalOnly,build:git("rev-parse","--short","HEAD"),startedAt:new Date().toISOString(),
  experiment:nrdProbe?"same-path-cpu-nrd-signals":nrdOff?"same-path-cpu-control-no-nrd":ddgiOff?"same-path-cpu-control-no-ddgi":cacheOff?"same-path-cpu-control-no-cache":cpuControl?"same-path-cpu-control":"representative-ab",controlRepeats:cpuControl?3:0,smoke,scenes:[]};
try{
  for(const scene of scenes){
    const dir=path.join(out,scene.key);await make(dir,{recursive:true});
    const bookmarks=JSON.parse(await read(path.join(root,scene.path.replace(".sscene",".cameras.json")),"utf8"));
    const camera=bookmarks.slots.find(s=>s.index===1);
    if(!camera)throw new Error("authored bookmark 1 missing");
    const entry={...scene,dir,camera};report.scenes.push(entry);
    const args=[path.join(root,scene.path),dir,...["posX","posY","posZ","pitch","yaw"].map(k=>String(camera[k])),
      ...(smoke?["--smoke"]:nrdProbe?["--cpu-control-nrd-probe"]:nrdOff?["--cpu-control-no-nrd"]:ddgiOff?["--cpu-control-no-ddgi"]:cacheOff?["--cpu-control-no-cache"]:cpuControl?["--cpu-control"]:[])];
    const log=createWriteStream(path.join(dir,"process.log"));
    await new Promise((resolve,reject)=>{
      const proc=spawn(path.join(root,"build/bin/Release/SmileShadowWorkloadBenchmark.exe"),args,
        {cwd:path.join(root,"build/bin/Release"),windowsHide:true});
      let pending="";
      proc.stdout.on("data",b=>{
        log.write(b);pending+=b.toString("utf8");const lines=pending.split(/\r?\n/);pending=lines.pop();
        for(const line of lines)if(/matched CPU\/GPU frames/.test(line))console.log("["+scene.key+"] "+line);
      });
      proc.stderr.on("data",b=>{log.write(b);process.stderr.write(b);});
      proc.on("error",reject);
      proc.on("close",code=>{log.end();code===0?resolve():reject(new Error(scene.key+": benchmark exited "+code+"; inspect "+dir));});
    });
    const meta=JSON.parse(await read(path.join(dir,"metadata.json"),"utf8"));
    if(!smoke&&meta.build!==report.build)throw new Error("stale/dirty executable: "+meta.build+" versus "+report.build);
    if(meta.radianceCacheAllowed!==!cacheOff)throw new Error("native radiance cache policy differs from experiment");
    if(meta.ddgiTerminatorOff!==ddgiOff)throw new Error("native DDGI terminator policy differs from experiment");
    if(meta.nrdAllowed!==!nrdOff)throw new Error("native NRD policy differs from experiment");
    if(meta.nrdIndirectDiagnostics!==nrdProbe)throw new Error("native NRD signal probe differs from experiment");
    entry.passed=true;
  }
  report.passed=true;
}catch(e){report.passed=false;report.error=e.stack??String(e);process.exitCode=1;console.error(report.error);
}finally{
  report.finishedAt=new Date().toISOString();
  const dest=path.join(out,"run.json");await write(dest,JSON.stringify(report,null,2),"utf8");console.log(dest);
}
