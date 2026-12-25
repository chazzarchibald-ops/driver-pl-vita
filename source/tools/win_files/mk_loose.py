"""mk_loose.py (Port 12-24): res/loose.tsv, the prototype's videos and music as files: archive offset size sha1 group file. From list_fmv.tsv and list_music.tsv (names, places and sizes; nothing of the game's content)."""
import csv, os, re, sys
R = os.path.join(os.path.dirname(os.path.abspath(__file__)), "res"); out = {}; names = set()
def rd(f):
    r = list(csv.reader(open(os.path.join(R, f), encoding="utf-8", newline=""), delimiter="\t")); return [dict(zip(r[0], x)) for x in r[1:]]
for f, ext in (("list_fmv.tsv", ".bik"), ("list_music.tsv", ".wma")):
    for x in rd(f):
        a, o = x.get("proto_archive", ""), x.get("proto_offset", "")
        if not a.startswith("L"): continue
        k = (a, int(o, 0)); g = "videos" if ext == ".bik" else "speech" if x["kind"] == "speech" else "music"
        n = x["name"]
        if n.startswith("("): s = "unnamed_%s_%X" % k
        else:
            p = n.rsplit(".", 1)[0].split("\\"); s = p[-1]
            if p[0] == "TERRITORY": s = "_".join([p[-1], p[1]] + ([p[p.index("LOCALE") + 1]] if "LOCALE" in p else []))
        s = re.sub(r"[^A-Za-z0-9_\-]", "_", s)
        if k in out: continue                                        # the same recording under two names: one file
        fn = "%s/%s%s" % (g, s, ext)
        if fn.lower() in names: fn = "%s/%s_%s_%X%s" % (g, s, a, k[1], ext)
        assert fn.lower() not in names, fn
        names.add(fn.lower()); assert re.fullmatch(r"[0-9a-f]{40}", x["proto_sha1"]), x; out[k] = (int(x["proto_size"]), x["proto_sha1"], g, fn)
with open(os.path.join(R, "loose.tsv"), "w", newline="\n") as f:
    f.write("archive\toffset\tsize\tsha1\tgroup\tfile\n")
    for (a, o), (z, h, g, fn) in sorted(out.items(), key=lambda t: (t[0][0], t[0][1])): f.write("%s\t0x%X\t%d\t%s\t%s\t%s\n" % (a, o, z, h, g, fn))
for g in ("videos", "music", "speech"): v = [z for z, _, q, _ in out.values() if q == g]; print(g, len(v), "%.1f MB" % (sum(v) / 1048576))
# every place the game or the player can ask for is in the list
for f, a, o in (("mapping_fmv.tsv", "proto_archive", "proto_offset"), ("mapping_music.tsv", "proto_archive", "proto_offset"), ("cut_tracks.tsv", "proto_archive", "proto_offset"), ("list_combined_music.tsv", "archive", "offset")):
    miss = [x["name"] for x in rd(f) if x.get(a, "").startswith("L") and x.get("source", "proto") == "proto" and (x[a], int(x[o], 0)) not in out]; print(f, "missing", miss); assert not miss
