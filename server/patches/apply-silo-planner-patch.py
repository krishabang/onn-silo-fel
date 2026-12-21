#!/usr/bin/env python3
"""Apply the Silo planner patch: let HLS copy DTS and TrueHD audio instead of converting it to AAC.

Usage: apply-silo-planner-patch.py /path/to/silo-src/internal/playback/plan_v3.go

Written against Silo commit cf67b46d5d5074e56d2cd0e98d6f4ef1f009a737 (the one DUMB pins). It stops with an error if the
source differs, so it never half-applies.
"""
import sys

p = sys.argv[1]
s = open(p).read()

# 1. hlsNativeAudioCodecV3: add dts and truehd to the codecs that are copied into HLS
orig = 'case "aac", "ac3", "eac3", "mp3":'
done = 'case "aac", "ac3", "eac3", "mp3", "dts", "truehd":'
if done not in s:
    stale = 'case "aac", "ac3", "eac3", "mp3", "dts":'
    src = stale if stale in s else orig
    assert s.count(src) == 1, "hlsNativeAudioCodecV3 case line not found exactly once"
    s = s.replace(src, done)

# 2. HLSCopyFitsMPEGTS: TrueHD cannot go into MPEG-TS, keep it out of that path
old = 'return audioCodec == "" || hlsNativeAudioCodecV3(audioCodec)\n'
new = 'return audioCodec == "" || (hlsNativeAudioCodecV3(audioCodec) && !strings.EqualFold(strings.TrimSpace(audioCodec), "truehd"))\n'
if new not in s:
    assert s.count(old) == 1, "HLSCopyFitsMPEGTS return line not found exactly once"
    s = s.replace(old, new)

open(p, "w").write(s)
print("patched", p)
