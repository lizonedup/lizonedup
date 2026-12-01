p = "/home/ubuntu/lzd/FEMU_lzd/hw/femu/zns/lizone.c"
lines = open(p).read().split(chr(10))
out = [l for l in lines if l.strip() != "LZ.zones[zid].incoming_refs, dst, (const char *)"" + chr(92) + "n");"]
open(p, "w").write(chr(10).join(out))
print("cleaned2")
