import fs from 'node:fs';
import {execFileSync} from 'node:child_process';
import {randomInt} from 'node:crypto';
import assert from 'node:assert/strict';
const dir=fs.mkdtempSync(process.argv[2]+'/five-'),m=dir+'/m',img=dir+'/img',ck=dir+'/ck';
fs.mkdirSync(m);
const run=(cmd,...args)=>execFileSync(cmd,args,{encoding:'utf8',timeout:90000}).trim();
const device=run('findmnt','-no','MAJ:MIN','-T',dir);
const stat=()=>fs.readFileSync(`/sys/dev/block/${device}/stat`,'utf8').trim().split(/\s+/).map(Number);
const op=x=>JSON.parse(run('./five',m,x));
const flush=mod=>{
 run('sync','-f',m);
 if(mod){const f=fs.openSync(img,'r+');fs.fsyncSync(f);fs.closeSync(f)}
};
const drop=()=>run('dd','if='+img,'of=/dev/null','iflag=nocache','count=0','status=none');
const tests={tree:['clean','time','folio'],seq:['size','time','folio','clean'],sync:['wait','noop','time'],restore:['hint','ra']};
const ids=['','clean','wait','time','size','hint','ra'];
for(let rep=1;rep<=5;rep++){
 const order=Object.entries(tests).flatMap(([test,modes])=>['base','bundled','ext4','tmpfs',...modes].map(mode=>({test,mode})));
 for(let i=order.length-1;i;i--){const j=randomInt(i+1);[order[i],order[j]]=[order[j],order[i]]}
 for(const {test,mode} of order){
   const mod=!['tmpfs','ext4'].includes(mode),clone=test==='restore', row={rep,test,mode};
   const mount=()=>run('mount','-t','tmpdskfs',img,m);
   if(mod){
     run('truncate','-s','4G',img);
     const id=ids.indexOf(mode);
     run('insmod',id>0?'./trial.ko':mode==='noop'?'./base.ko':`./${mode}.ko`,
         ...id>0?[`trial=${id}`]:[],...clone?['tmpdskfs_checkpoint='+ck]:[],...mode==='noop'?['tmpdskfs_fsync_noop=1']:[]);
     mount();
   }else if(mode==='tmpfs')run('mount','-t','tmpfs','tmpfs',m);
   assert.equal(run('findmnt','-no','FSTYPE','-T',m),mod?'tmpdskfs':mode);
   const s=stat(),t=performance.now();
   [row.write,row.cpu]=op(test==='tree'?'c':test==='sync'?'s':'w');
   if(test!=='sync')flush(mod);
   row.total=performance.now()-t;
   row.written=(stat()[6]-s[6])*512;
   if(mod)row.alloc=fs.statSync(img).blocks*512;
   if(test==='tree'){
     [row.warm]=op('r');
     op('d');
     [row.evict]=op('r');
   }else if(test==='seq'){
     [row.warm]=op('v');
   }else if(clone){
     if(mod)run('umount',m);
     for(const x of ['p','v']){
       if(mod)drop();
       else run('dd','if='+m+'/big','of=/dev/null','iflag=nocache','count=0','status=none');
       const st=stat(),a=performance.now();
       if(mod)mount();
       op(x);
       row[x]=performance.now()-a;
       if(mod)run('umount',m);
       row[x+'bytes']=(stat()[2]-st[2])*512;
     }
   }
   if((mod&&!clone)||mode==='tmpfs')run('umount',m);
   if(mod){
     run('rmmod','tmpdskfs');fs.unlinkSync(img);
     if(clone)fs.unlinkSync(ck);
   }
   if(mode==='ext4')for(const name of fs.readdirSync(m))fs.unlinkSync(m+'/'+name);
   fs.appendFileSync('measures/five.jsonl',JSON.stringify(row)+'\n');
 }
 console.log('finished',rep);
}
assert.deepEqual(run('dmesg').split('\n').filter(s=>/BUG:|WARNING: CPU|Oops:|general protection fault/.test(s)),[]);
