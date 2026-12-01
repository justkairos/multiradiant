import sys
from harness import *
import os
fresh()
for f in (WORK+"/saved_client.map",WORK+"/saved_host.map"):
    if os.path.exists(f): os.remove(f)
t=T("four",39116); t.start("@/base.map")
t.step('H',"paste @/A.map","wait 500","deselect")
t.step('C',"paste @/D2.map","wait 500","deselect")
t.cp("before")
# "save as" on the client replaces all its scene nodes; it must stay in the session, keep ids
t.step('C',"saveas @/saved_client.map",settle=1200)
t.cp("csaveas")
t.step('H',"selectbox -8 -8 -8 72 72 72","wait 300","move 0 0 64","wait 300","deselect")
t.step('C',"selectbox 100 -8 -8 200 72 72","wait 300","move 0 0 128","wait 300","deselect")
t.cp("afterc")
t.step('H',"saveas @/saved_host.map",settle=1200)
t.step('C',"selectbox -8 1000 -8 72 1100 72","wait 300","delete")
t.step('H',"selectbox 100 1000 -8 200 1100 72","wait 300","move 0 0 32","wait 300","deselect")
t.step('H',"verify",settle=1500)
t.cp("end")
t.finish()
print(t.run(120))
for label in t.cps:
    a,b,h=t.same(label); check("%s: scenes identical on both"%label,a); check("%s: synced state identical (%s)"%(label,h),b)
def P(label,w='C'): return t.scene(label,w)[0]
cl=open(t.f("client.log")).read(); hl=open(t.f("host.log")).read()
check("client stayed in the session through Save As", "session ended" not in cl.split("saveas")[1].split("quit")[0])
check("ids survived: state hash unchanged by client save-as", t.same("before")[2]==t.same("csaveas")[2])
a=P("afterc",'H')
check("edits after save-as sync both ways", at(a,(0,0,64,64,64,128)) and at(a,(128,0,128,192,64,192)))
e=P("end")
check("edits after host save-as sync", not at(e,(0,1024,0,64,1088,64)) and at(e,(128,1024,32,192,1088,96)))
check("no resync was needed", "out of sync" not in cl and "resent" not in hl)
check("files written", os.path.exists(WORK+"/saved_client.map") and os.path.exists(WORK+"/saved_host.map"))
sys.exit(0 if report() else 1)
