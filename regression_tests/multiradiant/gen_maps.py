"""Writes the small .map snippets the tests paste (brush primitives format)."""
import os, sys
WORK = os.environ.get("MR_WORK", "/tmp/mr")
os.makedirs(WORK, exist_ok=True)
os.chdir(WORK)
def cuboid(x0,y0,z0,x1,y1,z1,sh):
    tx="( ( 0.03125 0 0 ) ( 0 0.03125 0 ) ) %s 0 0 0"%sh
    f=[((x1,y1,z1),(x1,y0,z1),(x0,y1,z1)),((x1,y1,z1),(x0,y1,z1),(x1,y1,z0)),((x1,y1,z1),(x1,y1,z0),(x1,y0,z1)),
       ((x0,y0,z0),(x1,y0,z0),(x0,y1,z0)),((x0,y0,z0),(x0,y0,z1),(x1,y0,z0)),((x0,y0,z0),(x0,y1,z0),(x0,y0,z1))]
    s="{\nbrushDef\n{\n"
    for a,b,c in f:
        s+="( %d %d %d ) ( %d %d %d ) ( %d %d %d ) %s\n"%(*a,*b,*c,tx)
    return s+"}\n}\n"
def world(brushes): return '{\n"classname" "worldspawn"\n'+"".join(brushes)+"}\n"
def ent(cls,kv,brushes=()):
    return '{\n"classname" "%s"\n'%cls+"".join('"%s" "%s"\n'%p for p in kv)+"".join(brushes)+"}\n"
C="common/caulk"
open("A.map","w").write(world([cuboid(0,0,0,64,64,64,C),cuboid(128,0,0,192,64,64,C)]))
open("B.map","w").write(world([cuboid(512,0,0,576,64,64,C)])+ent("light",[("origin","544 32 128"),("light","300")]))
open("C.map","w").write(world([cuboid(256,0,0,320,64,64,C)]))
open("D1.map","w").write(world([cuboid(0,512,0,64,576,64,C)]))
open("D2.map","w").write(world([cuboid(0,1024,0,64,1088,64,C)])+ent("func_door",[("angle","90")],[cuboid(128,1024,0,192,1088,64,C)]))
open("base.map","w").write(world([cuboid(-4096,-4096,-512,-4032,-4032,-448,C)]))
open("P.map","w").write(world(["""{
patchDef2
{
common/caulk
( 3 3 0 0 0 )
(
( ( 0 2048 0 0 0 ) ( 0 2080 0 0 0.5 ) ( 0 2112 0 0 1 ) )
( ( 32 2048 0 0.5 0 ) ( 32 2080 32 0.5 0.5 ) ( 32 2112 0 0.5 1 ) )
( ( 64 2048 0 1 0 ) ( 64 2080 0 1 0.5 ) ( 64 2112 0 1 1 ) )
)
}
}
"""]))
