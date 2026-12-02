"""Two-instance test harness for multiradiant.

Starts a host and a client Radiant (each with its own HOME so they keep separate
settings), feeds each a script through MULTIRADIANT_SCRIPT, and keeps the two in
step with marker files (touch / waitfile). See README.md in this folder.
"""
import os, re, subprocess, shutil, sys
HERE = os.path.dirname(os.path.abspath(__file__))
WORK = os.environ.get("MR_WORK", "/tmp/mr")                      # scratch dir, also holds the generated .map snippets
RADIANT = os.environ.get("MR_RADIANT", os.path.join(HERE, "..", "..", "install", "radiant.x86_64"))
HOMES = os.environ.get("MR_HOMES", "/home/claude")               # contains h1, h2, h3: pre-configured Radiant homes
MAPS = os.environ.get("MR_BIGMAP", "/home/claude/q3/baseq3/maps/grabtex.map")
RUN = WORK + "/run"
BIG="-9000 -9000 -9000 9000 9000 9000"
class T:
    def __init__(s, name, port=39111):
        s.name=name; s.port=port; s.out={'H':["name Hosty"],'C':["name Clienty"]}; s.n=0; s.cps=[]
    def f(s,x): return "%s/%s_%s"%(RUN,s.name,x)
    def start(s, hostmap=None):
        if hostmap: s.out['H']+=["open "+hostmap,"wait 500"]
        s.out['H']+=["host %d"%s.port,"touch "+s.f("hosted"),"waitfile "+s.f("joined")]
        s.out['C']+=["waitfile "+s.f("hosted"),"join 127.0.0.1 %d"%s.port,"wait 2500","touch "+s.f("joined")]
    def step(s, who, *cmds, settle=800):
        o='C' if who=='H' else 'H'; s.n+=1; fn=s.f("step%d"%s.n)
        s.out[who]+=list(cmds)+["wait %d"%settle,"touch "+fn]
        s.out[o]+=["waitfile "+fn,"wait 300"]
    def both(s, hcmds, ccmds, settle=1200):
        s.n+=1
        for w,c in (('H',hcmds),('C',ccmds)):
            o='C' if w=='H' else 'H'
            s.out[w]+=list(c)+["touch "+s.f("step%d_%s"%(s.n,w)),"waitfile "+s.f("step%d_%s"%(s.n,o)),"wait %d"%settle]
    def cp(s, label):
        s.cps.append(label)
        s.both(["dump "+s.f(label+"_H.dump"),"dumpscene "+s.f(label+"_H.scene")],["dump "+s.f(label+"_C.dump"),"dumpscene "+s.f(label+"_C.scene")],settle=200)
    def finish(s):
        s.both(["wait 300","quit"],["quit"],settle=0)
    def run(s, timeout=120):
        for w in 'HC': open(s.f(w+".txt"),"w").write(expand("\n".join(s.out[w])+"\n"))
        return launch({"h1": s.f("H.txt"), "h2": s.f("C.txt")}, {"h1": s.f("host.log"), "h2": s.f("client.log")}, timeout, stagger=1.0)
    def scene(s,label,w):
        P=[];E=[]
        for line in open(s.f("%s_%s.scene"%(label,w))).read().split("\n"):
            if line.startswith("P "):
                cls,box,text=[x.strip() for x in line[2:].split("|",2)]
                b=tuple(float(x) for x in box.split())
                P.append(dict(cls=cls,box=b,text=text))
            elif line.startswith("E "):
                cls,kv=line[2:].split("|",1); E.append(dict(cls=cls.strip(),kv=kv.strip()))
        return P,E
    def same(s,label):
        a=open(s.f(label+"_H.scene")).read(); b=open(s.f(label+"_C.scene")).read()
        c=open(s.f(label+"_H.dump")).read().split("\n")[0]; d=open(s.f(label+"_C.dump")).read().split("\n")[0]
        return a==b, c==d, c
def expand(text):
    """script text uses @/ for the scratch dir"""
    return text.replace("@/", WORK + "/")
def launch(scripts, logs, timeout, stagger=0.0):
    """scripts/logs: {home name: path}. Runs one Radiant per home, returns their exit codes."""
    import time
    subprocess.run("pkill -f radiant.x86_64; sleep 0.5", shell=True)
    procs = []
    for home, script in scripts.items():
        base = os.path.join(HOMES, home)
        subprocess.run("rm -f %s/.netradiant/*/*.pid %s/.netradiant/*/*/*.pid" % (base, base), shell=True)
        env = dict(os.environ, HOME=base, MULTIRADIANT_SCRIPT=script, MULTIRADIANT_SETTINGS=base + "/.netradiant/")
        procs.append(subprocess.Popen(["timeout", str(timeout), RADIANT], env=env, stdout=open(logs[home], "w"), stderr=subprocess.STDOUT))
        time.sleep(stagger)
    return "exit codes: " + " ".join(str(p.wait()) for p in procs)
def at(P, box, tol=0.6):
    return [p for p in P if all(abs(p['box'][i]-box[i])<=tol for i in range(6))]
results=[]
def check(name, cond):
    results.append((name,bool(cond))); print(("PASS " if cond else "FAIL ")+name)
def report():
    bad=[n for n,c in results if not c]
    print("\n%d checks, %d failed"%(len(results),len(bad)))
    return not bad
def fresh():
    shutil.rmtree(RUN,ignore_errors=True); os.makedirs(RUN)
