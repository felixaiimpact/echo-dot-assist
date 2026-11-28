#!/usr/bin/env python3
"""hassmic Live's port in root's firewall (scripts/device/lockdown.sh, LIVE_JUMP; docs/live.md "Design": the link):
TCP 28934 lies in the 16384-32767 that stock's rule admits from anywhere, so a jump to hassmic_in (a RETURN for each
private and link-local source, then DROP) sits third in INPUT, after the two for the plugins' ports, and only the local
network reaches the link's listener.  live.c refuses any other source itself as well; this is the wall before it.

On the PC with a stand-in iptables that keeps positions as the kernel does: both ways of loading (load_once,
load_each), the check (wrong) agreeing, loaded twice without a second jump, a jump gone or pushed down by a rule of
stock's noticed and mended, IPv4 only; and a TCP SYN to 28934 walked through the loaded INPUT chain: from the internet
dropped, from each private range and link-local admitted (by stock's own rule for the range), another port untouched."""
import ipaddress, json, os, re, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
fails = 0


def check(what, ok, extra=""):
    global fails
    print(("ok   " if ok else "FAIL ") + what + ("" if ok else f"\n     {extra}"))
    fails += 0 if ok else 1


# iptables, iptables-restore, ip6tables, ip6tables-restore: rules kept per table in IPT_DIR/<table>.json, "-S" printed
# as the kernel's iptables prints them, -I at its position within the chain
FAKE = r'''#!/usr/bin/env python3
import json, os, sys
st = os.environ["IPT_DIR"] + "/" + os.path.basename(sys.argv[0]).replace("-restore", "") + ".json"
s = json.load(open(st)) if os.path.exists(st) else {"pol": "ACCEPT", "rules": [], "chains": []}
def chain(c): return [i for i, r in enumerate(s["rules"]) if r.startswith("-A " + c + " ")]
def cmd(a):
    if a[:1] == ["-N"]:
        if a[1] in s["chains"]: sys.exit(1)
        s["chains"].append(a[1])
    elif a[:1] == ["-F"]: s["rules"] = [r for r in s["rules"] if not r.startswith("-A " + a[1] + " ")]
    elif a[:1] == ["-P"]: s["pol"] = a[2]
    elif a[:1] == ["-A"]: s["rules"].append(" ".join(a))
    elif a[:1] == ["-I"]:
        n = int(a[2]) if a[2].isdigit() else 1; body = a[3:] if a[2].isdigit() else a[2:]
        idx = chain(a[1]); r = "-A " + a[1] + " " + " ".join(body)
        if n - 1 < len(idx): s["rules"].insert(idx[n - 1], r)
        elif n - 1 == len(idx): s["rules"].insert(idx[-1] + 1 if idx else len(s["rules"]), r)
        else: sys.exit(1)
    elif a[:1] == ["-D"]:
        r = "-A " + " ".join(a[1:])
        if r not in s["rules"]: sys.exit(1)
        s["rules"].remove(r)
    else: sys.exit(2)
a = [x for x in sys.argv[1:] if x not in ("-w", "--noflush")]
if sys.argv[0].endswith("-restore"):
    for l in sys.stdin.read().split("\n"):
        if l.startswith(":") and not l.startswith(":INPUT"):
            c = l[1:].split()[0]
            if c not in s["chains"]: s["chains"].append(c)
            cmd(["-F", c])
        elif l.startswith(":INPUT"): s["pol"] = l.split()[1]
        elif l[:2] in ("-A", "-D", "-I"): cmd(l.split())
elif a[:1] == ["-S"]:
    if len(a) > 1 and a[1] not in ("INPUT", "OUTPUT"): print("\n".join(["-N " + a[1]] + [r for r in s["rules"] if r.startswith("-A " + a[1] + " ")]))
    elif len(a) > 1: print("\n".join(["-P " + a[1] + " " + (s["pol"] if a[1] == "INPUT" else "ACCEPT")] + [r for r in s["rules"] if r.startswith("-A " + a[1] + " ")]))
    else: print("\n".join(["-P INPUT " + s["pol"]] + ["-N " + c for c in s["chains"]] + s["rules"]))
    sys.exit(0)
else: cmd(a)
json.dump(s, open(st, "w"))
'''

OWN = "192.168.1.40"


def firewall(tmp, steps):
    """one shell over lockdown.sh's functions (its text up to the command line), paths moved into TMP, the stand-ins
    first in PATH: its output"""
    b = tmp + "/bin"; os.makedirs(b, exist_ok=True)
    for n in ("iptables", "iptables-restore", "ip6tables", "ip6tables-restore"):
        with open(f"{b}/{n}", "w") as f: f.write(FAKE)
        os.chmod(f"{b}/{n}", 0o755)
    with open(f"{b}/ifconfig", "w") as f:
        f.write(f'#!/bin/sh\necho "wlan0     Link encap:Ethernet  HWaddr 00:11:22:33:44:55"\necho "          inet addr:{OWN}  Bcast:192.168.1.255  Mask:255.255.255.0"\n')
    os.chmod(f"{b}/ifconfig", 0o755)
    os.makedirs(tmp + "/net", exist_ok=True)
    with open(tmp + "/net/fib_trie", "w") as f:
        f.write(f"Local:\n  +-- 192.168.1.0/24 2 0 2\n     |-- {OWN}\n        /32 host LOCAL\n")
    os.makedirs(tmp + "/hassmic/state", exist_ok=True)
    open(tmp + "/hassmic/state/config", "a").close()
    open(tmp + "/device.conf", "a").close()
    t = open(ROOT + "/scripts/device/lockdown.sh").read()
    t = t[:t.index('OTA_ONLY=; [ "$1" = ota-only ]')]
    t = (t.replace("/data/local/hassmic", tmp + "/hassmic").replace("/data/system", tmp + "/system")
          .replace('CONF="$HERE/device.conf"', f'CONF="{tmp}/device.conf"').replace("/proc/net/", tmp + "/net/"))
    with open(tmp + "/f.sh", "w") as f: f.write(t + "\nHAVE6=1; DNS=; ADB=1\n" + steps + "\n")
    return subprocess.run(["sh", tmp + "/f.sh"], capture_output=True, text=True,
                          env={**os.environ, "PATH": b + ":" + os.environ["PATH"], "IPT_DIR": tmp}).stdout


def table(tmp, t="iptables"):
    return json.load(open(f"{tmp}/{t}.json"))


def verdict(tab, src, dport, proto="tcp", iface="wlan0"):
    """a new connection's first packet through INPUT as the kernel walks it (the forms lockdown.sh and stock write)"""
    rules = tab["rules"]
    def walk(chain, depth=0):
        for r in rules:
            if not r.startswith("-A " + chain + " "): continue
            w = r.split()[2:]
            def opt(k): return w[w.index(k) + 1] if k in w else None
            if opt("-i") and opt("-i") != iface: continue
            if opt("-p") and opt("-p") != proto: continue
            if opt("-s") and ipaddress.ip_address(src) not in ipaddress.ip_network(opt("-s"), strict=False): continue
            if opt("-d"): continue                          # (none of ours: multicast, the Echo's own)
            if "--state" in w and "NEW" not in opt("--state"): continue
            if "--uid-owner" in w or "--gid-owner" in w or "--sport" in w: continue
            d = opt("--dport")
            if d:
                lo, _, hi = d.partition(":"); hi = hi or lo
                if not int(lo) <= dport <= int(hi): continue
            j = opt("-j")
            if j in ("ACCEPT", "DROP"): return j
            if j == "RETURN": return None
            if j and depth < 4:
                v = walk(j, depth + 1)
                if v: return v
        return None
    return walk("INPUT") or tab["pol"]


JUMP = "-A INPUT -i wlan0 -p tcp -m tcp --dport 28934 -j hassmic_in"
FIRST = ["-A INPUT -i wlan0 -p udp -m udp --sport 28940:28999 -j hassmic_self", "-A INPUT -i wlan0 -p udp -m udp --dport 28940:28999 -j hassmic_in", JUMP]
STOCK = "-A INPUT -i wlan0 -p tcp -m tcp --dport 16384:32767 -j ACCEPT"

for name, load in (("load_once", "kiosk_state; load_once iptables; load_once ip6tables"), ("load_each", "kiosk_state; load_each iptables; load_each ip6tables")):
    with tempfile.TemporaryDirectory() as tmp:
        o = firewall(tmp, f"{load}; wrong && echo RIGHT")
        ins = [r for r in table(tmp)["rules"] if r.startswith("-A INPUT ")]
        check(f"{name}: Live's port third in INPUT, after the plugins' two, and the check agrees", "RIGHT" in o and ins[:3] == FIRST, o + "\n     " + "\n     ".join(ins[:6]))
        check(f"{name}: hassmic_in: the local network's sources, then DROP",
              [r for r in table(tmp)["rules"] if r.startswith("-A hassmic_in")] == [f"-A hassmic_in -s {d} -j RETURN" for d in ("10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16", "169.254.0.0/16")] + ["-A hassmic_in -j DROP"])
        check(f"{name}: IPv4 only (the link's listener is)", "28934" not in json.dumps(table(tmp, "ip6tables")))
        o = firewall(tmp, f"{load}; {load}; wrong && echo RIGHT")
        check(f"{name}: loaded twice: one jump", "RIGHT" in o and table(tmp)["rules"].count(JUMP) == 1, o)
        # a SYN to the link through what stock admits (its rule for the range, as firewall.sh has it)
        tab = table(tmp); tab["rules"].append(STOCK)
        check(f"{name}: from the internet: dropped", verdict(tab, "198.51.100.9", 28934) == "DROP" and verdict(tab, "8.8.8.8", 28934) == "DROP")
        check(f"{name}: from each private range and link-local: admitted", all(verdict(tab, a, 28934) == "ACCEPT" for a in ("10.1.2.3", "172.20.0.9", "192.168.1.7", "169.254.3.4")))
        check(f"{name}: another port of the range untouched (stock's rule)", verdict(tab, "198.51.100.9", 28931) == "ACCEPT")
        # gone, or pushed down by a rule of stock's: noticed, and the next load mends it
        js = table(tmp); js["rules"].remove(JUMP); json.dump(js, open(f"{tmp}/iptables.json", "w"))
        o = firewall(tmp, "wrong || echo NOTICED")
        check(f"{name}: the jump gone: noticed", "NOTICED" in o and "Live's port is not third" in o, o)
        o = firewall(tmp, f"{load}; wrong && echo RIGHT")
        check(f"{name}: and mended", "RIGHT" in o and [r for r in table(tmp)["rules"] if r.startswith("-A INPUT ")][:3] == FIRST, o)
        js = table(tmp); i = js["rules"].index(JUMP); js["rules"].insert(i, STOCK); json.dump(js, open(f"{tmp}/iptables.json", "w"))
        o = firewall(tmp, "wrong || echo NOTICED")
        check(f"{name}: a rule of stock's ahead of it: noticed", "NOTICED" in o, o)
        o = firewall(tmp, f"{load}; wrong && echo RIGHT")
        check(f"{name}: and mended", "RIGHT" in o and [r for r in table(tmp)["rules"] if r.startswith("-A INPUT ")][:3] == FIRST and table(tmp)["rules"].count(JUMP) == 1, o)

print("FAILED" if fails else "all good")
sys.exit(1 if fails else 0)
