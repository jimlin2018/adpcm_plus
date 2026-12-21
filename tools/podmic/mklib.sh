L=/home/jim/adpcm_plus/deliver/podmic_adpcm_v2
for f in 120 144; do
gcc -O2 -std=c11 -ffp-contract=off -DADP_FRAME_NS=$f -shared -fPIC -I$L/include -I$L/src $L/src/podmic_adpcm.c $L/src/podmic_adpcm_tables_$f.c -o /home/jim/adpcm_plus/out/podmic_opt/libpodmic$f.so || exit 1
done
