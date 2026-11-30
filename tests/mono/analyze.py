#!/usr/bin/env python3
"""Spectral checks on the WAVs written by test_mono: harmonic purity and formant position."""
import sys, numpy as np, soundfile as sf, os
D = os.path.join(os.path.dirname(os.path.abspath(__file__)), "out")

def seg(name, t0=0.6, t1=1.0):
    x, fs = sf.read(os.path.join(D, name)); return x[int(t0*fs):int(t1*fs)], fs

def hnr(name, f0, t0=0.6, t1=1.0):
    """Energy within +-3% of harmonics of f0 vs. everything else (dB), up to 8 kHz."""
    x, fs = seg(name, t0, t1); X = np.abs(np.fft.rfft(x*np.hanning(len(x))))**2
    f = np.fft.rfftfreq(len(x), 1/fs); band = (f > 0.5*f0) & (f < 8000)
    h = f/f0; near = np.abs(h-np.round(h)) < 0.03*np.maximum(1, 1/np.maximum(h,1e-9))
    return 10*np.log10(X[band & near].sum()/max(X[band & ~near].sum(), 1e-30))

def envelope_peak(name, lo=300, hi=1100, t0=0.7, t1=1.1):
    """Frequency of the first-formant peak of a smoothed (cepstrally liftered) spectrum."""
    x, fs = seg(name, t0, t1); X = np.log(np.abs(np.fft.rfft(x*np.hanning(len(x))))+1e-9)
    c = np.fft.irfft(X); q = int(fs/600)  # lifter: keep quefrencies below ~1.6 ms
    c[q:-q] = 0; E = np.fft.rfft(c).real; f = np.fft.rfftfreq(len(x), 1/fs)
    m = (f > lo) & (f < hi); return f[m][np.argmax(E[m])]

def centroid(name, t0=0.7, t1=1.1):
    x, fs = seg(name, t0, t1); X = np.abs(np.fft.rfft(x*np.hanning(len(x)))); f = np.fft.rfftfreq(len(x), 1/fs)
    return (f*X).sum()/X.sum()

if __name__ != "__main__": raise SystemExit
print("Harmonic-to-noise ratio (dB, higher = cleaner):")
for n, f0, *tt in [("t1_A3_plus45c_in.wav", 220*2**(0.45/12)), ("t1_A3_plus45c_out.wav", 220),
              ("t1_C2_in.wav", 65.406*2**(0.4/12), 0.15, 1.15), ("t1_C2_out.wav", 65.406, 0.15, 1.15),
              ("t1_C6_in.wav", 1046.5*2**(0.4/12)), ("t1_C6_out.wav", 1046.5)]:
    print(f"  {n:28s} {hnr(n, f0, *tt):6.1f}")
A3 = 220.0
for n, st in [("t1_vowel_in.wav", 0.3), ("t1_vowel_out_tr0.wav", 0), ("t1_vowel_out_tr+5_pf.wav", 5), ("t1_vowel_out_tr+5_nopf.wav", 5),
              ("t1_vowel_out_tr-7_pf.wav", -7), ("t1_vowel_out_tr-12_pf.wav", -12), ("t1_vowel_out_tr0_fmt+4.wav", 0)]:
    print(f"  {n:28s} HNR {hnr(n, A3*2**(st/12), 0.7, 1.1):6.1f} dB   F1 peak {envelope_peak(n):6.0f} Hz   centroid {centroid(n):6.0f} Hz")
