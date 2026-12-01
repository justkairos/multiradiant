import sys
from harness import *
fresh()
t=T("two",39112); t.start(MAPS)
t.cp("join")
# patches + many objects edited in place
t.step('H',"selectbox -9000 -13000 -9000 9000 -12000 9000","wait 500","move 0 0 128","wait 800","deselect",settle=1500)
t.cp("bulkmove")
t.step('C',"selectbox -9000 -13000 -9000 9000 -12000 9000","wait 500","cmd CloneSelection","wait 800","move 2048 0 0","wait 800","deselect",settle=1500)
t.cp("clone")
t.step('H',"verify",settle=2500)
# connection loss: client drops, both keep editing, client rejoins and takes the host's state
t.step('C',"leave")
t.step('H',"paste @/A.map","wait 500","deselect")
t.step('C',"paste @/D1.map","wait 500","deselect","join 127.0.0.1 39112","wait 4000",settle=500)
t.cp("rejoin")
# restore the agreed checkpoint
t.step('H',"verify",settle=2500)
t.cp("agreed")
t.step('C',"selectbox -8 -8 -8 200 72 72","wait 300","delete","wait 300")
t.step('H',"paste @/B.map","wait 500","deselect")
t.cp("diverged")
t.step('H',"restore",settle=2500)
t.cp("restored")
# host opens another map mid-session
t.step('H',"open @/base.map","wait 1500","paste @/A.map","wait 500","deselect",settle=1500)
t.cp("newmap")
t.step('C',"selectbox -8 -8 -8 72 72 72","wait 300","move 0 0 64","wait 300","deselect")
t.cp("end")
t.finish()
print(t.run(200))
for label in t.cps:
    a,b,h=t.same(label); check("%s: scenes identical on both"%label,a); check("%s: synced state identical (%s)"%(label,h),b)
def P(label,w='C'): return t.scene(label,w)[0]
n0=len(P("join")); n1=len(P("clone"))
check("join: big map arrived (%d primitives)"%n0, n0>1000)
check("clone: client's clones exist on host (%d -> %d)"%(n0,n1), n1>n0 and len(P("clone",'H'))==n1)
rj=P("rejoin")
check("rejoin: client has what host made while it was away", at(rj,(0,0,0,64,64,64)))
check("rejoin: client's offline edit was replaced by host state", not at(rj,(0,512,0,64,576,64)))
check("agreed == rejoin state", open(t.f("agreed_H.scene")).read()==open(t.f("rejoin_H.scene")).read())
check("diverged: edits after the checkpoint happened", open(t.f("diverged_H.scene")).read()!=open(t.f("agreed_H.scene")).read())
check("restored: host restore brought everybody back to the agreed state", open(t.f("restored_C.scene")).read()==open(t.f("agreed_H.scene")).read())
check("newmap: client follows host to another map", len(P("newmap"))==3)
check("end: client edit in new map synced", at(P("end",'H'),(0,0,64,64,64,128)))
import glob
check("client wrote disconnect autosave", glob.glob(HOMES+"/h2/.netradiant/1.6.0/multiradiant/grabtex/disconnect_*.map"))
check("client's pre-join map was kept", glob.glob(HOMES+"/h2/.netradiant/1.6.0/multiradiant/prejoin/prejoin_*.map"))
sys.exit(0 if report() else 1)
