#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# rei01: las tablas del BOMBO -> firmware/gen/obv_kick_tables.h (CAÍDA: -60 dB en 40 ms .. 3 s; BARRIDO: tau 2 .. 25 ms)
import math
fs=44100.0
def q30(x): return int(round(x*(1<<30)))
kdec=[]
for v in range(128):
    T=0.04*(75.0**(v/127.0))   # -60 dB time
    kdec.append(q30(math.exp(math.log(0.001)/(T*fs))))
pdec=[]
for v in range(128):
    tau=0.002*(12.5**(v/127.0))
    pdec.append(q30(math.exp(-1/(tau*fs))))
def arr(name,a,typ="uint32_t"):
    s="static const %s %s[128] = {\n"%(typ,name)
    for i in range(0,128,8): s+="    "+", ".join(str(x) for x in a[i:i+8])+",\n"
    return s+"};\n"
print("/* (generado por tools/gen_kick.py) */")
print(arr("KICK_DEC",kdec))
print(arr("KICK_SWP",pdec))
ag=[]
for i in range(256):
    f=40.0*(400.0**(i/255.0))   # (rei01 0.4) the ACID filter: 40 Hz .. 16 kHz
    ag.append(min(int(round((1-math.exp(-2*math.pi*f/fs))*32768)),29000))
print("static const uint16_t ACID_G[256] = {")
for i in range(0,256,16): print("    "+", ".join(str(x) for x in ag[i:i+16])+",")
print("};   /* (the ACID ladder's one-pole g, Q15, capped at 0.885) */")
print("#define KICK_CLK_K %d   /* el CLIC: tau 1,2 ms */"%q30(math.exp(-1/(0.0012*fs))))
