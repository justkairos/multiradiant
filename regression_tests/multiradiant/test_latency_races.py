import sys, os
os.environ["MULTIRADIANT_LAG_MS"] = "250"   # every message takes 250 ms each way
from harness import *
fresh()
t=T("lag",39117); t.start("@/base.map")
A1=(0,0,0,64,64,64); A2=(128,0,0,192,64,64)
t.step('H',"paste @/A.map","wait 800","deselect",settle=1500)
t.cp("start")
# both grab and move the same brush before either can hear about the other
t.both(["selectbox -8 -8 -8 72 72 72","wait 100","move 0 0 64"],["selectbox -8 -8 -8 72 72 72","wait 100","move 0 64 0"],settle=2500)
t.cp("selectrace")
t.both(["deselect"],["deselect"],settle=1500)
# both delete/move different things at once, then both undo at once
t.both(["selectbox 100 -8 -8 200 72 72","wait 100","move 0 0 32","wait 50","deselect"],["paste @/D1.map","wait 50","deselect"],settle=2500)
t.cp("parallel")
t.both(["undo"],["undo"],settle=2500)
t.cp("parallelundo")
# client edits a brush several times in a row faster than the round trip
t.step('C',"selectbox 100 -8 -8 200 72 72","wait 600","move 0 0 16","move 0 0 16","move 0 0 16","move 16 0 0","wait 50","deselect",settle=2500)
t.cp("burst")
# same unlocked brushes changed by both at the same instant (map-wide find/replace)
t.both(["findreplace textures/common/caulk textures/base_wall/basewall01"],["findreplace textures/common/caulk textures/base_wall/basewall02"],settle=3000)
t.cp("race")
t.step('H',"verify",settle=2500)
t.cp("end")
t.finish()
print(t.run(120))
for label in t.cps:
    a,b,h=t.same(label); check("%s: scenes identical on both"%label,a); check("%s: synced state identical (%s)"%(label,h),b)
def P(label,w='C'): return t.scene(label,w)[0]
r=P("selectrace")
check("selectrace: exactly one of the two moves survived", (len(at(r,(0,0,64,64,64,128)))==1) != (len(at(r,(0,64,0,64,128,64)))==1) and not at(r,A1))
p=P("parallel")
check("parallel: independent edits both landed", at(p,(128,0,32,192,64,96)) and at(p,(0,512,0,64,576,64)))
u=P("parallelundo")
check("parallelundo: each mapper undid only their own edit", at(u,A2) and not at(u,(0,512,0,64,576,64)))
b=P("burst",'H')
check("burst: four quick edits arrive intact", at(b,(144,0,48,208,64,112)))
rc=P("race")
tex=set(x for p in rc for x in ("basewall01","basewall02","caulk") if x in p['text'])
check("race: no brush left half-way (textures seen: %s)"%sorted(tex), "caulk" not in tex)
cl=open(t.f("client.log")).read(); hl=open(t.f("host.log")).read()
check("converged without a full resync", "out of sync" not in cl)
sys.exit(0 if report() else 1)
