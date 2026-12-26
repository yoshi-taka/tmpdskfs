import fs from 'node:fs';
import assert from 'node:assert/strict';
const groups=new Map();
assert.equal(process.argv.length-2,4,'expected two runners per architecture');
const med=values=>{
  assert(values.every(Number.isFinite));
  const v=[...values].sort((a,b)=>a-b);
  return +((v[Math.floor(v.length/2)]+v[Math.floor((v.length-1)/2)])/2).toFixed(2);
};
const locks=new Set();
for(const dir of process.argv.slice(2)){
  const src=dir+'/measures/';
  const host=fs.readFileSync(src+'host','utf8');
  const arch=host.includes('aarch64')?'arm64':'x86_64';
  const ow=fs.existsSync(src+'ow.jsonl');
  if(!ow)locks.add(host.match(/(\w{64})  package-lock.json/)[1]);
  const data=fs.readFileSync(src+(ow?'ow':'disk')+'.jsonl','utf8').trim().split('\n').map(x=>JSON.parse(x));
  const modes=[...new Set(data.map(r=>r.mode))].sort();
  const names=[...new Set(data.map(r=>r.test??r.name))].sort();
  assert.equal(names.length,ow?(names.includes('aligned')?5:4):3);
  for(const name of names){
    const id=arch+' '+name;
    const group=groups.get(id)??[];
    for(let rep=0;rep<=5;rep++){
      const rows=data.filter(x=>(x.test??x.name)===name && x.rep===rep);
      const pair=Object.fromEntries(rows.map(x=>[x.mode,x]));
      const expected=modes.filter(m=>ow||rep||!['ext4','tmpfs'].includes(m));
      assert.equal(rows.length,expected.length);
      assert.deepEqual(Object.keys(pair).sort(),expected);
      group.push(pair);
    }
    groups.set(id,group);
  }
}
assert(locks.size<=1);
console.log('mode,writeMs,totalMs,readKiB,writeKiB,allocKiB,profileCallsOrFills,write%,total%,wins,runnerMedians%,deviceReadOps,deviceWriteOps,vsBundled%,vsExt4%');
for(const [id,rows] of groups){
  const p=rows.filter(r=>r.base.rep>0),profiles=rows.filter(r=>!r.base.rep);
  assert.equal(profiles.length,2);
  assert.equal(p.length,profiles.length*5);
  console.log(id,p.length);
  for(const m of Object.keys(p[0]).sort()){
    const val=f=>p.every(r=>Number.isFinite(f(r[m])))?med(p.map(r=>f(r[m]))):'-';
    const diff=(r,k)=>100*(r[m][k]/r.base[k]-1);
    const t=p.map(r=>diff(r,'total'));
    const counts=profiles.map(r=>r[m]?.calls??r[m]?.fills??'-');
    console.log([m,val(r=>r.write),val(r=>r.total),val(r=>r.readBytes/1024),
      val(r=>(r.writeBytes??r.deviceBytes)/1024),val(r=>r.alloc/1024),counts.join('/'),
      med(p.map(r=>diff(r,'write'))),med(t),t.filter(x=>x<0).length,
      profiles.map((_,i)=>med(t.slice(i*5,i*5+5))).join('/'),
      val(r=>r.readOps),val(r=>r.writeOps),...['bundled','ext4'].map(ref=>med(p.map(r=>100*(r[m].total/r[ref].total-1))))].join(','));
  }
}
