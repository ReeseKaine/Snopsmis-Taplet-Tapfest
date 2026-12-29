#!/usr/bin/env python3
"""dlc_download.py -- fetch Tapped Out DLC from EA's download server (written for this port).

  dlc_download.py OUTDIR index               download the index files, print sizes per tier/language
  dlc_download.py OUTDIR get LANGS TIERS     download packages (e.g. "all" "all,100,mp3", then "en" "all,ipad,ipad3,iphone,retina")
Index FileSize values are in KB (rounded), so they only give the approximate total.

Files keep the server's folder layout (OUTDIR/dlc/..., OUTDIR/<section>/...). Finished files
are skipped on rerun; partial downloads go to *.part and restart.
"""
import io, os, sys, time, zipfile, urllib.request
import xml.etree.ElementTree as ET
from collections import defaultdict

BASE = "http://oct2018-4-35-0-uam5h44a.tstodlc.eamobile.com/netstorage/gameasset/direct/simpsons/"

def fetch(url, dest, expect=None):
    if os.path.exists(dest) and os.path.getsize(dest) > 0 and (expect is None or os.path.getsize(dest) == expect):
        return True
    os.makedirs(os.path.dirname(dest), exist_ok=True)
    for attempt in range(5):
        try:
            with urllib.request.urlopen(urllib.request.Request(url, headers={"User-Agent": "tsto-pc-port"}), timeout=60) as r, open(dest + ".part", "wb") as f:
                while True:
                    b = r.read(1 << 20)
                    if not b: break
                    f.write(b)
            os.replace(dest + ".part", dest)
            return True
        except urllib.error.HTTPError as e:
            print(f"  HTTP {e.code}: {url}"); return False
        except Exception as e:
            print(f"  retry {attempt + 1}: {e}"); time.sleep(3)
    return False

def unzip_first(path):
    with zipfile.ZipFile(path) as z:
        return z.read(z.infolist()[0])

def packages(out):
    """Yield one dict per Package in every section index (indexes must be downloaded)."""
    master = ET.fromstring(unzip_first(os.path.join(out, "dlc", "DLCIndex.zip")))
    for item in master.findall("./IndexFile"):
        rel = item.get("index").replace(":", "/")
        if not os.path.exists(os.path.join(out, rel)): continue    # gone from the server (404)
        root = ET.fromstring(unzip_first(os.path.join(out, rel)))
        for p in root.iter("Package"):
            d = {"tier": p.get("tier", ""), "index": rel}
            for c in p:
                d[c.tag] = c.get("val", c.get("name", ""))
            yield d

def main():
    out, cmd = sys.argv[1], sys.argv[2]
    if cmd == "index":
        if not fetch(BASE + "dlc/DLCIndex.zip", os.path.join(out, "dlc", "DLCIndex.zip")): sys.exit(1)
        master = ET.fromstring(unzip_first(os.path.join(out, "dlc", "DLCIndex.zip")))
        idx = [i.get("index").replace(":", "/") for i in master.findall("./IndexFile")]
        for rel in idx:
            fetch(BASE + rel, os.path.join(out, rel))
        print(f"{len(idx)} section indexes")
        sizes = defaultdict(lambda: [0, 0]); seen = set()
        for p in packages(out):
            fn = p.get("FileName", "")
            if not fn or fn in seen: continue
            seen.add(fn)
            k = (p.get("Language", "?"), p["tier"])
            sizes[k][0] += 1; sizes[k][1] += int(p.get("FileSize", "0") or 0) * 1024    # index sizes are in KB
        for (lang, tier), (n, b) in sorted(sizes.items()):
            print(f"  lang {lang:4} tier {tier:8} {n:6} files {b / 2**30:8.2f} GB")
    elif cmd == "get":
        langs, tiers = set(sys.argv[3].split(",")), set(sys.argv[4].split(","))
        todo, seen = [], set()
        for p in packages(out):
            fn = p.get("FileName", "")
            if fn and fn not in seen and p.get("Language") in langs and p["tier"] in tiers:
                seen.add(fn); todo.append((fn, int(p.get("FileSize", "0") or 0) * 1024))
        total = sum(s for _, s in todo); done = 0; fails = 0
        print(f"{len(todo)} files, {total / 2**30:.2f} GB", flush=True)
        for i, (fn, size) in enumerate(todo):
            rel = fn.replace(":", "/")
            if not fetch(BASE + rel, os.path.join(out, rel)): fails += 1
            done += size
            if i % 50 == 0: print(f"  {i + 1}/{len(todo)}  {done / 2**30:.2f} GB", flush=True)
        print(f"finished: {len(todo) - fails} ok, {fails} failed", flush=True)

main()
