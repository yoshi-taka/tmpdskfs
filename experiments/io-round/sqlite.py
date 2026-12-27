import sqlite3, sys, time
path = sys.argv[1]+"/db"
c = sqlite3.connect(path)
assert c.execute("pragma journal_mode=delete").fetchone()[0]=="delete"
c.execute("pragma synchronous=full")
c.execute("create table entries(id integer primary key, body blob)")
start = time.monotonic_ns()
for i in range(50):
    with c:
        c.execute("insert into entries values (?,?)", (i,bytes([i])*501))
print((time.monotonic_ns()-start)/1e6)
c.close()
c = sqlite3.connect(path)
assert c.execute("pragma integrity_check").fetchone()==("ok",)
assert c.execute("select * from entries order by id").fetchall()==[(i,bytes([i])*501) for i in range(50)]
c.close()
