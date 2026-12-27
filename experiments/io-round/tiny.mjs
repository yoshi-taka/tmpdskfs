import fs from 'node:fs';
import {execFileSync} from 'node:child_process';
import {randomInt} from 'node:crypto';
import assert from 'node:assert/strict';
const dir=fs.mkdtempSync(process.argv[2]+'/five-'),m=dir+'/m',img=dir+'/img';
fs.mkdirSync(m);
const run=(cmd,...args)=>execFileSync(cmd,args,{encoding:'utf8',timeout:90000}).trim();
const device=run('findmnt','-no','MAJ:MIN','-T',dir);
const stat=()=>fs.readFileSync(`/sys/dev/block/${device}/stat`,'utf8').trim().split(/\s+/).map(Number);
const op=x=>JSON.parse(run('./tiny',m,x));
const flush=mod=>{
 run('sync','-f',m);
 if(mod){const f=fs.openSync(img,'r+');fs.fsyncSync(f);fs.closeSync(f)}
};
const modes=process.argv.slice(3);
if(!modes.length)modes.push('dense-meta','time','both');
const tests=['tree','churn','npm','seq','sqlite'];
const tar=process.argv[2]+'/npm.tar';
const expected=run('tar','tf',tar).length;
assert(expected>10000);
for(let rep=1;rep<=5;rep++){
 const order=tests.flatMap(test=>['base','bundled','ext4','tmpfs',...modes].map(mode=>({test,mode})));
 for(let i=order.length-1;i;i--){const j=randomInt(i+1);[order[i],order[j]]=[order[j],order[i]]}
 for(const {test,mode} of order){
   const mod=!['tmpfs','ext4'].includes(mode), row={rep,test,mode};
   const mount=()=>run('mount','-t','tmpdskfs',img,m);
   if(mod){
     run('truncate','-s','4G',img);
     run('insmod',`./${mode}.ko`);
     mount();
   }else if(mode==='tmpfs')run('mount','-t','tmpfs','tmpfs',m);
   assert.equal(run('findmnt','-no','FSTYPE','-T',m),mod?'tmpdskfs':mode);
   const s=stat(),t=performance.now();
   if(test==='sqlite'){
     row.db=+run('python3','experiments/io-round/sqlite.py',m);
   }else if(test==='npm'){
     run('tar','xf',tar,'-C',m);
     row.write=performance.now()-t;
     flush(mod);
   }else{
     [row.write,row.cpu]=op(test==='seq'?'w':'c');
     if(test==='churn')[row.unlink]=op('u');
     const start=performance.now();
     flush(mod);
     row.flush=performance.now()-start;
   }
   row.total=performance.now()-t;
   row.written=(stat()[6]-s[6])*512;
   if(mod){
     row.alloc=fs.statSync(img).blocks*512;
     if(mode!=='bundled')row.chunks=Number(fs.readFileSync('/sys/module/tmpdskfs/parameters/tmpdskfs_live_chunks','utf8'));
   }
   if(test==='tree'){
     [row.warm]=op('r');
     op('d');
     [row.evict]=op('r');
     [row.unlink]=op('u');
   }else if(test==='seq'){
     [row.warm]=op('v');
   }else if(test==='npm'){
     const start=performance.now();
     execFileSync('tar',['cf','-','-C',m,'node_modules'],{stdio:['ignore','ignore','inherit']});
     row.warm=performance.now()-start;
     run('diff','-qr','--no-dereference',process.argv[2]+'/project/node_modules',m+'/node_modules');
   }
   const detach=performance.now();
   if(mod||mode==='tmpfs')run('umount',m);
   if(mod)row.detach=performance.now()-detach;
   if(mod){
     if(mode!=='bundled')assert.equal(Number(fs.readFileSync('/sys/module/tmpdskfs/parameters/tmpdskfs_live_chunks','utf8')),0);
     run('rmmod','tmpdskfs');fs.unlinkSync(img);
   }
   if(mode==='ext4')for(const name of fs.readdirSync(m))fs.rmSync(m+'/'+name,{recursive:true});
   fs.appendFileSync('measures/tiny.jsonl',JSON.stringify(row)+'\n');
 }
 console.log('finished',rep);
}
assert.deepEqual(run('dmesg').split('\n').filter(s=>/BUG:|WARNING: CPU|Oops:|general protection fault/.test(s)),[]);
