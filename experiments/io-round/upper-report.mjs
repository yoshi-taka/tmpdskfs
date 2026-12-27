import fs from 'node:fs';
import assert from 'node:assert/strict';
const [root,round]=process.argv.slice(2);
const first=round==='first';
assert(['first','second','third'].includes(round));
const control=round==='third'?'dirty':'fresh';
const med=a=>{
  assert(a.length&&a.every(Number.isFinite));
  const s=a.toSorted((x,y)=>x-y);
  return (s[Math.floor((s.length-1)/2)]+s[Math.floor(s.length/2)])/2;
};
const f=x=>Number(x.toFixed(3));
const read=p=>fs.readFileSync(p,'utf8').trim().split('\n');
for(const arch of ['ubuntu-24.04','ubuntu-24.04-arm']){
  const dirs=Array.from({length:first?4:2},(_,i)=>`${root}/${round}/${arch}-${i+1}`);
  const samples=dirs.map(d=>{
    assert(read(d+'/host')[0].includes(arch.endsWith('arm')?'aarch64':'x86_64'));
    const rows=read(d+'/data.jsonl').map(JSON.parse);
    const map=new Map(rows.map(r=>[[r.test,r.mode,r.rep,+r.trace].join(),r]));
    assert.equal(map.size,rows.length);
    assert.equal(rows.length,first?450:330);
    for(const r of rows){
      if(['base','candidate'].includes(r.mode)&&['501','half','churn'].includes(r.test))
        assert.equal(r.alloc,{'501':5042176,half:2523136,churn:0}[r.test]);
    }
    if(!first){
      const checks=read(d+'/boundaries.jsonl').map(JSON.parse);
      assert.equal(checks.length,12);
      for(const r of checks){
        const expectedFailure=r.mode==='candidate'&&(r.test==='range'||(round==='second'&&['splice','mmap'].includes(r.test)));
        assert.equal(r.ok,!expectedFailure);
      }
    }
    return (test,mode,rep,trace=0)=>{
      const r=map.get([test,mode,rep,trace].join());
      assert(r,`${d} ${test} ${mode} ${rep}`);
      return r;
    };
  });
  console.log(arch);
  for(const test of first?['501','1025','4096','half','churn','edit','repeat','tar','ci']:['501','half','churn','edit','repeat','read','warm','tar','ci']){
    const modes=['base','candidate','bundled','rc','tmpfs','ext4',...first?['wide',...['ci','1025','4096'].includes(test)?[]:['control','page','dirty','finish']]:[control]];
    const rows=mode=>samples.flatMap(get=>[1,2,3,4,5].map(i=>get(test,mode,i)));
    for(const mode of modes){
      const b=rows(mode),a=rows('base');
      const pairs=k=>b.map((r,i)=>100*(r[k]/a[i][k]-1));
      const keys=['create','cpu','syncfs','total','verify','throughRead'].filter(k=>a[0][k]!==undefined);
      const metrics=keys.map(k=>`${k}=${f(med(b.map(r=>r[k])))}(${f(med(pairs(k)))}%)`).join(' ');
      const delta=pairs('total');
      const runners=samples.map((_,i)=>f(med(delta.slice(i*5,i*5+5))));
      const alloc=b[0].alloc===undefined?'-':med(b.map(r=>r.alloc));
      console.log(test,mode,metrics,`wins=${delta.filter(x=>x<0).length}`,`runner=${runners}`,`alloc=${alloc}`);
    }
    if((first?['501','churn','tar','ci','edit']:['501','churn','read','warm','edit']).includes(test)){
      for(const mode of ['base','candidate',first?'wide':control]){
        const t=samples.map(get=>get(test,mode,5,1));
        console.log('trace',test,mode,'upper wb folios',t.map(r=>r.folios.split(',')[2]).join(','),'backing calls incl checks unless tar/ci',t.map(r=>+(r.beforeRead??r.stats).match(/backing_calls=(\d+)/)[1]).join(','));
      }
    }
  }
  const counters=dirs.filter(d=>fs.existsSync(d+'/base-1.csv'));
  if(counters.length){
    const pmu=mode=>counters.flatMap(d=>[1,2,3,4,5].map(i=>{
      const rows=read(`${d}/${mode}-${i}.csv`).filter(l=>l&&!l.startsWith('#')).map(l=>l.split(','));
      assert(rows.every(r=>+r[4]>=99&&+r[0]>=0));
      return Object.fromEntries(rows.map(r=>[r[2],+r[0]/10000]));
    }));
    const a=pmu('base'),b=pmu('candidate');
    for(const k of Object.keys(a[0])){
      if([...a,...b].some(r=>!r[k])){console.log('pmu',k,'unusable');continue;}
      const delta=b.map((x,i)=>100*(x[k]/a[i][k]-1));
      console.log('pmu',k,f(med(a.map(r=>r[k]))),f(med(b.map(r=>r[k]))),f(med(delta)),delta.filter(x=>x<0).length);
    }
  }
  const mem=dirs.flatMap(d=>{
    const rows=read(`${d}/${first?'memory':'limited'}`).map(r=>r.split(' '));
    assert.equal(rows.length,10);
    return [1,2,3,4,5].map(i=>mode=>{
      const r=rows.find(r=>r[0]===mode&&+r[1]===i);
      assert(r&&+r[2]>0);
      return r;
    });
  });
  for(const [i,label] of [[2,'peak'],[3,'current'],[4,'slab']]){
    const value=m=>mem.map(get=>get(m)[i]/1048576);
    const a=value('base'),b=value('candidate');
    console.log(label,'MiB',f(med(a)),f(med(b)),f(med(b.map((x,i)=>x-a[i]))));
  }
}
