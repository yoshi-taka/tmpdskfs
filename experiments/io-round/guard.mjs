import fs from 'node:fs';
import assert from 'node:assert/strict';
const [root, candidate='candidate', reference='base']=process.argv.slice(2);
const median=a=>{
  const s=a.toSorted((a,b)=>a-b);
  return (s[4]+s[5])/2;
};
const tests={tree:['write','flush','total','warm','evict','unlink'],churn:['write','unlink','total'],npm:['write','total','warm'],seq:['write','total','warm'],sqlite:['db','total']};
for(const arch of ['ubuntu-24.04','ubuntu-24.04-arm']){
  const pairs=[1,2].flatMap(n=>{
    const dir=`${root}/${arch}-${n}`;
    const host=fs.readFileSync(`${dir}/host`,'utf8');
    assert(host.includes(arch.endsWith('arm')?'aarch64':'x86_64'));
    const rows=fs.readFileSync(`${dir}/tiny.jsonl`,'utf8').trim().split('\n').map(JSON.parse);
    return Array.from({length:5},(_,i)=>(test,mode)=>{
      const match=rows.filter(r=>r.test===test&&r.mode===mode&&r.rep===i+1);
      assert.equal(match.length,1,`${dir} ${test} ${mode} ${i+1}`);
      return match[0];
    });
  });
  for(const [test,keys] of Object.entries(tests)){
    const lines=[];
    for(const k of [...keys,'alloc','chunks','written']){
      const values=mode=>pairs.map(get=>get(test,mode)[k]);
      const a=values(candidate),b=values(reference);
      if(k==='chunks'&&[candidate,reference].some(m=>['bundled','ext4','tmpfs'].includes(m)))continue;
      if(k==='alloc'&&[candidate,reference].some(m=>['ext4','tmpfs'].includes(m)))continue;
      assert([...a,...b].every(x=>Number.isFinite(x)&&x>=0));
      if(!keys.includes(k)){
        lines.push(`${k}:${median(b)}→${median(a)}`);
        if(k==='alloc'&&reference==='base'&&median(a)>median(b))process.exitCode=1;
        continue;
      }
      assert(b.every(x=>x>0));
      const delta=a.map((x,i)=>100*(x/b[i]-1));
      const slow=delta.filter(x=>x>0).length;
      const flag=median(delta)>5&&slow>=8;
      if(flag)process.exitCode=1;
      lines.push(`${flag?'!':''}${k}:${median(b).toFixed(1)}→${median(a).toFixed(1)}(${median(delta).toFixed(1)}%,${slow})`);
    }
    console.log(arch,test,lines.join(' '));
  }
  if(candidate==='candidate'&&reference==='base'&&fs.existsSync(`${root}/${arch}-1/memory`)){
    const peaks=[1,2].flatMap(n=>{
      const rows=fs.readFileSync(`${root}/${arch}-${n}/memory`,'utf8').trim().split('\n').map(s=>s.split(' '));
      assert.equal(rows.length,10);
      return Array.from({length:5},(_,i)=>{
        const peak=mode=>{
          const row=rows.find(([m,r])=>mode===m&&+r===i+1);
          assert(row&&+row[2]>0&&+row[5]>0);
          return +row[2];
        };
        return (peak(candidate)-peak(reference))/1048576;
      });
    });
    console.log(arch,'100k writer peak delta MiB',median(peaks),'lower',peaks.filter(x=>x<0).length);
    if(median(peaks)>0)process.exitCode=1;
  }
}
