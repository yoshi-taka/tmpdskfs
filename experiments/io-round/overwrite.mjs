import fs from 'node:fs';
import {execFileSync} from 'node:child_process';
import {randomInt} from 'node:crypto';
import assert from 'node:assert/strict';
const dir=fs.mkdtempSync(process.argv[2]+'/ow-'),m=dir+'/m',img=dir+'/img';
fs.mkdirSync(m);
const run=(cmd,...args)=>execFileSync(cmd,args.map(String),{encoding:'utf8',timeout:120000}).trim();
const device=run('findmnt','-no','MAJ:MIN','-T',dir);
const sectors=()=>fs.readFileSync(`/sys/dev/block/${device}/stat`,'utf8').trim().split(/\s+/).map(Number);
const fills=()=>Number(fs.readFileSync('/sys/module/tmpdskfs/parameters/tmpdskfs_mmap_stats','utf8').split(',')[0]);
const tests={small:[1000,501,0],aligned:[1000,4096,0],mixed:[1000,5001,0],large:[1,16*1024*1024,0],partial:[128,3072,51]};
for(let rep=0;rep<=5;rep++){
 const order=['base','skip','bundled','ext4','tmpfs'].flatMap(mode=>Object.keys(tests).map(test=>({mode,test})));
 for(let i=order.length-1;i;i--){const j=randomInt(i+1);[order[i],order[j]]=[order[j],order[i]]}
 for(const {mode,test} of order){
   const module=!['tmpfs','ext4'].includes(mode);
   const op=phase=>run('./overwrite',m,...tests[test],phase);
   const flush=()=>{
     run('sync','-f',m);
     if(module){const f=fs.openSync(img,'r+');fs.fsyncSync(f);fs.closeSync(f)}
   };
   const drop=()=>{
     op('drop');
     if(module)run('dd','if='+img,'of=/dev/null','iflag=nocache','count=0','status=none');
   };
   if(module){
     run('truncate','-s','4G',img);
     run('insmod',`./${mode}.ko`,...(rep?[]:['tmpdskfs_stats_enable=1']));
     run('mount','-t','tmpdskfs',img,m);
   }else if(mode==='tmpfs')run('mount','-t','tmpfs','tmpfs',m);
   assert.equal(run('findmnt','-no','FSTYPE','-T',m),module?'tmpdskfs':mode);
   op('init');flush();drop();
   const initial=module?fs.statSync(img).blocks*512:null;
   const count=!rep&&module?fills():0;
   const s=sectors(),t=performance.now();
   op('write');
   const write=performance.now()-t;
   flush();
   const total=performance.now()-t,end=sectors();
   const row={rep,mode,test,device,write,total,readBytes:(end[2]-s[2])*512,writeBytes:(end[6]-s[6])*512,initial};
   row.readOps=end[0]-s[0];
   row.writeOps=end[4]-s[4];
   if(!rep&&module)row.fills=fills()-count;
   if(module)row.alloc=fs.statSync(img).blocks*512;
   drop();op('verify');
   if(mode!=='ext4')run('umount',m);
   if(module){run('rmmod','tmpdskfs');fs.unlinkSync(img)}
   if(mode==='ext4')for(const name of fs.readdirSync(m))fs.unlinkSync(m+'/'+name);
   fs.appendFileSync('measures/ow.jsonl',JSON.stringify(row)+'\n');
 }
 console.log('finished',rep);
}
assert.deepEqual(run('dmesg').split('\n').filter(s=>/BUG:|WARNING: CPU|Oops:|general protection fault/.test(s)),[]);
