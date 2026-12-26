import fs from 'node:fs';
import {execFileSync} from 'node:child_process';
import {randomInt} from 'node:crypto';
import assert from 'node:assert/strict';
const root=process.argv[2], dir=fs.mkdtempSync((process.argv[3]||root)+'/pack-'), m=dir+'/mount', img=dir+'/img';
const call=(cmd,...args)=>execFileSync(cmd,args,{encoding:'utf8',timeout:90000}).trim();
const device=call('findmnt','-no','MAJ:MIN','-T',dir);
assert.equal(call('findmnt','-no','FSTYPE','-T',dir),'ext4');
const stat=`/sys/dev/block/${device}/stat`;
const sectors=()=>fs.readFileSync(stat,'utf8').trim().split(/\s+/).map(Number);
const fsync=path=>{
  const fd=fs.openSync(path,'r+');
  try {fs.fsyncSync(fd)} finally {fs.closeSync(fd)}
};
const modes=['base','bundled','batch','ext4','tmpfs'];
fs.mkdirSync(m);
const bytes={};
for(const [name,tree] of Object.entries({npm:'node_modules',tiny:'tiny',mixed:'mixed'})){
  const path=`${root}/project/${tree}`;
  bytes[name]=call('find',path,'-type','f','-printf','%s\\n').split('\n').reduce((a,b)=>a+Number(b),0);
}
for(let rep=0;rep<=5;rep++){
  const tests=modes.filter(mode=>rep||!['ext4','tmpfs'].includes(mode)).flatMap(mode=>Object.keys(bytes).map(name=>({mode,name})));
  for(let i=tests.length-1;i;i--){
    const j=randomInt(i+1);
    [tests[i],tests[j]]=[tests[j],tests[i]];
  }
  for(const {mode,name} of tests){
    const module=!['ext4','tmpfs'].includes(mode);
    const archive=`${root}/${name}.tar`;
    const row={mode,name,rep,device,bytes:bytes[name]};
    if(module){
      call('truncate','-s','4G',img);
      call('insmod',`./${mode}.ko`,...(!rep?['tmpdskfs_stats_enable=1']:[]));
    }
    if(mode==='tmpfs')call('mount','-t','tmpfs','-o','size=512M','tmpfs',m);
    call('dd',`if=${archive}`,'of=/dev/null','bs=1M','status=none');
    call('sync','-f',dir);
    const before=sectors();
    const t0=performance.now();
    if(module)call('mount','-t','tmpdskfs','-o',`build=${archive}`,img,m);
    else call('tar','xf',archive,'-C',m);
    const t1=performance.now();
    call('sync','-f',m);
    if(module)fsync(img);
    const t2=performance.now();
    const after=sectors();
    assert.equal(call('findmnt','-no','FSTYPE','-T',m),module?'tmpdskfs':mode);
    if(!rep)row.calls=Number(fs.readFileSync('/sys/module/tmpdskfs/parameters/tmpdskfs_data_stats','utf8').match(/backing_calls=(\d+)/)[1]);
    row.write=t1-t0;
    row.flush=t2-t1;
    row.total=t2-t0;
    row.deviceBytes=(after[6]-before[6])*512;
    row.writeOps=after[4]-before[4];
    row.alloc=module?fs.statSync(img).blocks*512:Number(call('du','-s','-B1',m).split(/\s+/)[0]);
    if(module) {
      call('./drop',m,'cold');
      call('./drop',img,'cold');
    }
    const start=performance.now();
    const tree=name==='npm'?'node_modules':name;
    call('diff','-qr','--no-dereference',`${root}/project/${tree}`,`${m}/${tree}`);
    row.compare=performance.now()-start;
    if(mode!=='ext4')call('umount',m);
    if(module){
      call('rmmod','tmpdskfs');
      fs.unlinkSync(img);
    }
    if(mode==='ext4')for(const p of fs.readdirSync(m))fs.rmSync(`${m}/${p}`,{recursive:true});
    fs.appendFileSync('measures/disk.jsonl',JSON.stringify(row)+'\n');
  }
  console.log('completed',rep);
}
const errors=call('dmesg').split('\n').filter(s=>/BUG:|WARNING: CPU|Oops:|general protection fault/.test(s));
assert.deepEqual(errors,[]);
