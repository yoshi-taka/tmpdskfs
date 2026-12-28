import fs from 'node:fs';
import {execFileSync,execFile} from 'node:child_process';
import {promisify} from 'node:util';
import {randomInt} from 'node:crypto';
import assert from 'node:assert/strict';
const t=process.argv[2],work=fs.mkdtempSync(t+'/ci-'),m=work+'/m',img=work+'/img';
fs.mkdirSync(m);
const run=(cmd,...args)=>execFileSync(cmd,args,{encoding:'utf8',timeout:120000,maxBuffer:8e6}).trim();
const now=()=>performance.now(),blocks=()=>fs.statSync(img).blocks*512;
const param=k=>fs.readFileSync('/sys/module/tmpdskfs/parameters/'+k,'utf8').trim();
const opts={base:'disposable',drop:'disposable',plain:'disposable',pipe:'disposable,pipeline',combo:'disposable,pipeline,large_folios'};
const modes=[...Object.keys(opts),'bundled','rc','ext4','tmpfs'];
const tests=['tar','git','discard','edits','parallel','npm','pnpm','cargo','scratch','remove'];
const index=fs.readFileSync(t+'/index','utf8').split('\0').filter(x=>x.endsWith('.js')&&!fs.lstatSync(t+'/project/'+x).isSymbolicLink());
assert(index.length>=1000);
const edits=index.slice(0,1000);
const extract=()=>run('tar','xf',t+'/npm.tar','-C',m);
const git=()=>run('git','-c','safe.directory=*','--git-dir='+t+'/project/.git','--work-tree='+m,'checkout-index','--all','--force','--prefix='+m+'/');
const compare=()=>run('diff','-qr','--no-dereference',t+'/project/node_modules',m+'/node_modules');
// pnpm writes absolute paths in executable wrappers. Generate the oracle
// on host ext4 at the same pathname with exactly the same offline flags.
const install=()=>run('pnpm','--dir',m,'install','--offline','--frozen-lockfile','--ignore-scripts','--store-dir',t+'/store','--reporter=silent','--package-import-method=copy');
for(const f of ['package.json','pnpm-lock.yaml'])fs.copyFileSync(t+'/pnp/'+f,m+'/'+f);
install();
fs.renameSync(m+'/node_modules',work+'/oracle');
for(const f of fs.readdirSync(m))fs.rmSync(m+'/'+f,{recursive:true});
for(let rep=1;rep<=5;rep++){
  const order=tests.flatMap(test=>modes.map(mode=>({mode,test})));
  for(let i=order.length-1;i;i--){const j=randomInt(i+1);[order[i],order[j]]=[order[j],order[i]]}
  if(rep===5)for(const test of tests)for(const mode of Object.keys(opts))order.push({mode,test,trace:true});
  for(const {mode,test,trace=false} of order){
    const mod=!['ext4','tmpfs'].includes(mode),current=mode in opts;
    const type=mode==='rc'?'rustfs':'tmpdskfs';
    const row={mode,test,rep,trace};
    if(mod){
      run('truncate','-s','4G',img);
      run('insmod',`./${['combo','plain'].includes(mode)?'pipe':mode}.ko`,...trace?['tmpdskfs_stats_enable=1']:[]);
    }
    const start=now();
    if(mod)run('mount','-t',type,...current?['-o',opts[mode]]:[],img,m);
    if(mode==='tmpfs')run('mount','-t','tmpfs','tmpfs',m);
    row.mount=now()-start;
    assert.equal(run('findmnt','-no','FSTYPE','-T',m),mod?type:mode);
    if(test==='edits'){
      extract();run('./phases',m,'0');
      if(mod){const fd=fs.openSync(img,'r+');fs.fsyncSync(fd);fs.closeSync(fd)}
    }
    if(test==='cargo')run('cp','-r',t+'/build/.',m);
    if(test==='npm'||test==='pnpm'){
      const npm=test==='npm';
      for(const f of ['package.json',npm?'package-lock.json':'pnpm-lock.yaml'])
        fs.copyFileSync(t+(npm?'/project/':'/pnp/')+f,m+'/'+f);
    }
    const a=now();
    if(test==='scratch'||test==='remove')run('./tiny',m,'c');
    if(test==='remove')run('./tiny',m,'u');
    if(test==='tar'||test==='discard')extract();
    if(test==='git')git();
    if(test==='parallel')await Promise.all([0,1,2,3].map(i=>promisify(execFile)('git',
      ['-c','safe.directory=*','--git-dir='+t+'/project/.git','--work-tree='+m,'checkout-index','--all','--force','--prefix='+m+'/'+i+'/'],{timeout:120000})));
    if(test==='npm')run('npm','--prefix',m,'ci','--offline','--cache',t+'/cache','--ignore-scripts','--no-audit','--no-fund');
    if(test==='pnpm')install();
    if(test==='cargo')run('cargo','build','-q','--offline','-j4','--lib','--manifest-path',m+'/Cargo.toml');
    if(test==='edits'){
      for(const rel of edits){
        const f=m+'/'+rel,content=fs.readFileSync(f);
        fs.writeFileSync(f+'.new',Buffer.concat([content,Buffer.from('\n// changed\n')]));
        fs.renameSync(f+'.new',f);
        fs.writeFileSync(f+'.tmp','discard');fs.unlinkSync(f+'.tmp');
      }
    }
    const b=now();
    row.work=b-a;
    if(!['discard','scratch'].includes(test)){
      run('./phases',m,'0');
      row.upper=now()-b;
      if(mod){const fd=fs.openSync(img,'r+');fs.fsyncSync(fd);fs.closeSync(fd)}
    }
    row.sync=now()-b;
    if(trace){
      row.calls=+param('tmpdskfs_data_stats').match(/backing_calls=(\d+)/)[1];
    }
    if(['tar','git','npm'].includes(test))compare();
    if(test==='parallel')for(let i=0;i<4;i++)run('diff','-qr','--no-dereference',t+'/project/node_modules',m+'/'+i+'/node_modules');
    if(test==='edits')for(const rel of edits){
      const expect=Buffer.concat([fs.readFileSync(t+'/project/'+rel),Buffer.from('\n// changed\n')]);
      assert(fs.readFileSync(m+'/'+rel).equals(expect));
      assert(!fs.existsSync(m+'/'+rel+'.tmp'));
    }
    if(test==='cargo')for(const name of ['tmpdskfs_engine','tmpdskfs_engine_kernel'])assert(fs.statSync(m+'/target/debug/lib'+name+'.rlib').size>0);
    if(test==='pnpm')run('diff','-qr','--no-dereference',work+'/oracle/.pnpm',m+'/node_modules/.pnpm');
    const u=now();
    if(mod||mode==='tmpfs')run('umount',m);
    else fs.rmSync(m+'/node_modules',{force:true,recursive:true});
    if(mode==='ext4')for(const f of fs.readdirSync(m))fs.rmSync(m+'/'+f,{force:true,recursive:true});
    row.clear=now()-u;
    row.total=row.mount+row.work+row.sync+row.clear;
    if(mod){
      row.alloc=blocks();
      if(current&&['scratch','remove'].includes(test))assert.equal(row.alloc,0);
      if(current)assert.equal(+param('tmpdskfs_live_chunks'),0);
      run('rmmod',mode==='rc'?'rustfs_probe':'tmpdskfs');fs.unlinkSync(img);
    }
    fs.appendFileSync('measures/data.jsonl',JSON.stringify(row)+'\n');
  }
  console.log('completed',rep);
}
assert.deepEqual(run('dmesg').split('\n').filter(s=>/BUG:|WARNING: CPU|Oops:|Busy inodes|general protection fault/.test(s)),[]);
