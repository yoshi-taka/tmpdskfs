import fs from 'node:fs';
import {execFileSync} from 'node:child_process';
import {randomInt} from 'node:crypto';
import assert from 'node:assert/strict';
const tmp=process.argv[2],dir=fs.mkdtempSync(tmp+'/pairs-'),m=dir+'/m',img=dir+'/img',tar=tmp+'/npm.tar';
fs.mkdirSync(m);
const run=(cmd,...args)=>execFileSync(cmd,args,{encoding:'utf8',timeout:120000,maxBuffer:8e6}).trim();
const param=k=>fs.readFileSync('/sys/module/tmpdskfs/parameters/'+k,'utf8').trim();
const modes=['bundled','base','rc','ext4','tmpfs','shared','index','lean','quiet','fast','auto','stamp','safe','locked'];
const cases=['501','half','churn','tar','ci','edit','read','4096'];
const shared=['tiny','many=1','arena=1'],index=[...shared,'indexed=1'],quiet=[...index,'quiet=1'],fast=[...quiet,'lean=1'];
const parameters={shared,index,lean:[...index,'lean=1'],quiet,fast,auto:[...fast,'skip_gone=1'],stamp:[...fast,'time_only=1'],safe:[...fast,'time_only=1','skip_gone=1'],locked:[...quiet,'time_only=1','skip_gone=1']};
const blocks=()=>fs.statSync(img).blocks*512;
const now=()=>performance.now();
const env=['--offline','--cache',tmp+'/cache','--ignore-scripts','--no-audit','--no-fund'];
for(let rep=1;rep<=5;rep++){
  const order=cases.flatMap(test=>modes.map(mode=>({test,mode})));
  for(let i=order.length-1;i;i--){let j=randomInt(i+1);[order[i],order[j]]=[order[j],order[i]]}
  if(rep===5)for(const test of cases)for(const mode of ['base',...Object.keys(parameters)])order.push({test,mode,trace:true});
  for(const {test,mode,trace=false} of order){
    const mod=!['ext4','tmpfs'].includes(mode),type=mode==='rc'?'rustfs':'tmpdskfs';
    const row={test,mode,rep,trace};
    const pack=mode in parameters&&!['auto','stamp','safe','locked'].includes(mode);
    const [ko,...args]=parameters[mode]??[mode];
    if(mod){
      run('truncate','-s','4G',img);
      run('insmod',`./${ko}.ko`,...args,...trace?['tmpdskfs_stats_enable=1']:[]);
    }
    const start=now();
    if(mod)run('mount','-t',type,img,m);
    if(mode==='tmpfs')run('mount','-t','tmpfs','tmpfs',m);
    row.mount=now()-start;
    assert.equal(run('findmnt','-no','FSTYPE','-T',m),mod?type:mode);
    if(['ci','tar'].includes(test)){
      if(test==='ci')for(const f of ['package.json','package-lock.json'])fs.copyFileSync(tmp+'/project/'+f,m+'/'+f);
      const a=now();
      if(test==='ci')run('npm','--prefix',m,'ci',...env);
      if(test==='tar'&&mode!=='build')run('tar','xf',tar,'-C',m);
      row.create=now()-a;
      run('./phases',m,String(+pack));
      row.syncfs=now()-a-row.create;
      if(mod){const fd=fs.openSync(img,'r+');fs.fsyncSync(fd);fs.closeSync(fd)}
      row.total=now()-a+row.mount;
      if(trace)row.calls=+param('tmpdskfs_data_stats').match(/backing_calls=(\d+)/)[1];
      run('diff','-qr','--no-dereference',tmp+'/project/node_modules',m+'/node_modules');
    }else{
      const size=+test||501;
      Object.assign(row,JSON.parse(run('env',...pack?['PACK=1']:[],...trace?['TRACE=1']:[],'./phases',m,'10000',String(size),test==='half'?'50':test==='churn'?'100':'0',mod?img:'-',test)));
    }
    if(mod)row.alloc=blocks();
    if(trace){
      if(mode in parameters)for(const name of ['groups','members','submitted','scan_ns','collect_ns','put_ns','alloc_ns','gone','early_calls','time_dirty'])row[name]=+param(name);
      row.stats=param('tmpdskfs_data_stats');
      row.folios=param('tmpdskfs_mmap_stats');
    }
    if(mod||mode==='tmpfs')run('umount',m);
    else for(const f of fs.readdirSync(m))fs.rmSync(m+'/'+f,{recursive:true});
    if(mod){
      if(mode!=='bundled'&&mode!=='rc')assert.equal(+param('tmpdskfs_live_chunks'),0);
      run('rmmod',mode==='rc'?'rustfs_probe':'tmpdskfs');fs.unlinkSync(img);
    }
    fs.appendFileSync('measures/data.jsonl',JSON.stringify(row)+'\n');
    if(['safe','locked','auto'].includes(mode)&&test==='churn')assert.equal(row.alloc,0);
  }
  console.log('completed',rep);
}
assert.deepEqual(run('dmesg').split('\n').filter(s=>/BUG:|WARNING: CPU|Oops:|general protection fault/.test(s)),[]);
