p = "/home/ubuntu/lzd/FEMU_lzd/hw/femu/zns/lizone.c"
s = open(p).read()
frags = [
 "             (unsigned long)hi, (unsigned)n->num_zones,
             (const char *)"\n");
",
 "                 (const char *)"\n");
",
]
for f in frags:
    if f in s:
        s = s.replace(f, "")
open(p, "w").write(s)
print("cleaned")
