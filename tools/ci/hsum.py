"""hsum.py OUTDIR LIST: md5 of all packets (K.pkt) and of all decoded outputs (K.dec then K.decl), keys in LIST order.
Prints 'pkt <md5> dec <md5>' (the format of hash_ref.txt)."""
import sys, hashlib
d, lst = sys.argv[1], sys.argv[2]
hp, hd = hashlib.md5(), hashlib.md5()
for k in open(lst).read().split():
    hp.update(open(f'{d}/{k}.pkt', 'rb').read())
    hd.update(open(f'{d}/{k}.dec', 'rb').read()); hd.update(open(f'{d}/{k}.decl', 'rb').read())
print('pkt', hp.hexdigest(), 'dec', hd.hexdigest())
