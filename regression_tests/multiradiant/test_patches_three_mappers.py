import sys
from harness import *
fresh()
# --- part 1: patches, wrong password
t=T("three",39113)
t.out['H']+=["open @/base.map","wait 500","host 39113 secret","touch "+t.f("hosted"),"waitfile "+t.f("joined")]
t.out['C']+=["waitfile "+t.f("hosted"),"join 127.0.0.1 39113 wrong","wait 2000","dump "+t.f("rejected.dump"),"join 127.0.0.1 39113 secret","wait 2500","touch "+t.f("joined")]
t.cp("join")
t.step('C',"paste @/P.map","wait 500","deselect")
t.cp("patch")
t.step('H',"selectbox -8 2000 -8 72 2200 72","wait 300","move 0 0 64","wait 300","shader textures/base_wall/concrete","wait 300","deselect")
t.cp("patchedit")
t.step('H',"undo")
t.cp("patchundo")
t.step('H',"undo")
t.cp("patchundo2")
t.finish()
print(t.run(90))
for label in t.cps:
    a,b,h=t.same(label); check("%s: scenes identical on both"%label,a); check("%s: synced state identical (%s)"%(label,h),b)
def P(label,w='C'): return t.scene(label,w)[0]
check("wrong password refused", "wrong password" in open(t.f("client.log")).read() and open(t.f("rejected.dump")).read().startswith("count=0"))
pp=[p for p in P("patch",'H') if 'patchDef2' in p['text']]
check("patch created by client exists on host", len(pp)==1)
pe=[p for p in P("patchedit") if 'patchDef2' in p['text']]
check("patch moved + retextured by host shows on client", len(pe)==1 and abs(pe[0]['box'][2]-64)<1 and 'concrete' in pe[0]['text'])
pu=[p for p in P("patchundo") if 'patchDef2' in p['text']]
check("undo 1: texture back, still moved", len(pu)==1 and 'caulk' in pu[0]['text'] and abs(pu[0]['box'][2]-64)<1)
pu=[p for p in P("patchundo2") if 'patchDef2' in p['text']]
check("undo 2: position back", len(pu)==1 and abs(pu[0]['box'][2]-0)<1)
# --- part 2: three mappers (time based: the harness markers only pair two instances)
S={'h1':"name Hosty\nopen @/base.map\nwait 500\nhost 39114\nwait 14000\npaste @/B.map\nwait 600\ndeselect\nwait 6000\nverify\nwait 3000\ndump @/run/m3_h1.dump\ndumpscene @/run/m3_h1.scene\nwait 1500\nquit\n",
   'h2':"name Two\nwait 5000\njoin 127.0.0.1 39114\nwait 9000\npaste @/A.map\nwait 600\ndeselect\nwait 9000\ndump @/run/m3_h2.dump\ndumpscene @/run/m3_h2.scene\nquit\n",
   'h3':"name Three\nwait 7000\njoin 127.0.0.1 39114\nwait 7000\npaste @/D2.map\nwait 600\ndeselect\nwait 3000\nselectbox -8 -8 -8 72 72 72\nwait 300\nmove 0 0 512\nwait 300\ndeselect\nwait 5200\ndump @/run/m3_h3.dump\ndumpscene @/run/m3_h3.scene\nquit\n"}
for h,sc in S.items():
    open(RUN+"/m3_%s.txt"%h,"w").write(expand(sc))
print(launch({h:RUN+"/m3_%s.txt"%h for h in S},{h:RUN+"/m3_%s.log"%h for h in S},80))
d=[open(RUN+"/m3_%s.dump"%h).read().split("\n")[0] for h in S]
sc=[open(RUN+"/m3_%s.scene"%h).read() for h in S]
check("3 mappers: all three scenes identical (%s)"%d[0], sc[0]==sc[1]==sc[2] and d[0]==d[1]==d[2])
P3=[]
for line in sc[0].split("\n"):
    if line.startswith("P "): P3.append(dict(box=tuple(float(x) for x in line.split("|")[1].split()),text=line))
check("3 mappers: everyone's work is there, incl. Three moving Two's brush", at(P3,(0,0,512,64,64,576)) and at(P3,(128,0,0,192,64,64)) and at(P3,(512,0,0,576,64,64)) and at(P3,(0,1024,0,64,1088,64)) and len(P3)==6)
sys.exit(0 if report() else 1)
