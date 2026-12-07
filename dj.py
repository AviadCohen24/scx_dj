#!/usr/bin/env python3
"""dj.py - listens to music and tells scx_dj how to schedule.

Hears audio (microphone, or a WAV file it plays), finds beats, BPM, bass,
treble, drops and silence, and writes them into the scx_dj BPF map with
bpftool. Without bpftool (or with --dry-run) it just prints what it would send,
so you can try the ears on any OS.

  sudo python3 dj.py                 # listen to the mic
  sudo python3 dj.py --file song.wav # play a file and schedule to it
  python3 dj.py --file song.wav --dry-run --no-play --fast   # analyse only, instantly
"""
import argparse
import json
import queue
import shutil
import struct
import subprocess
import sys
import time
from collections import deque

import numpy as np

BLOCK = 1024


class Ears:
    """Turns audio blocks into scheduler events."""

    def __init__(self, sr):
        self.sr = sr
        self.t = 0.0
        freqs = np.fft.rfftfreq(BLOCK, 1 / sr)
        self.window = np.hanning(BLOCK)
        self.bass_bins = (freqs >= 20) & (freqs < 250)
        self.treble_bins = (freqs >= 4000) & (freqs < 16000)
        per_sec = int(sr / BLOCK)
        self.recent = deque(maxlen=per_sec)        # ~1 s of bass energy
        self.long = deque(maxlen=per_sec * 8)      # ~8 s of bass energy
        self.beat_times = deque(maxlen=9)
        self.last_beat = -1.0
        self.last_drop = -1e9
        self.loud_at = -1e9
        self.bass_peak = self.treble_peak = 1e-9
        self.bpm = 120.0
        self.bass = self.treble = 0
        self.silent = True

    def feed(self, block):
        """Returns a set of events: 'beat', 'drop', 'silence'."""
        self.t += len(block) / self.sr
        events = set()

        rms = float(np.sqrt(np.mean(block ** 2)))
        if rms > 0.01:
            self.loud_at = self.t
        silent = self.t - self.loud_at > 1.0
        if silent != self.silent:
            self.silent = silent
            events.add("silence")
        if silent:
            return events

        spec = np.abs(np.fft.rfft(block * self.window)) ** 2
        bass = float(spec[self.bass_bins].sum())
        treble = float(spec[self.treble_bins].sum())
        self.bass_peak = max(bass, self.bass_peak * 0.999)
        self.treble_peak = max(treble, self.treble_peak * 0.999)
        self.bass = int(255 * min(1.0, bass / self.bass_peak))
        self.treble = int(255 * min(1.0, treble / self.treble_peak))

        # Beat: a bass spike well above the last second's average.
        if len(self.recent) == self.recent.maxlen:
            avg = sum(self.recent) / len(self.recent)
            if bass > 1.5 * avg and self.t - self.last_beat > 0.3:
                self.last_beat = self.t
                self.beat_times.append(self.t)
                self._update_bpm()
                events.add("beat")

        # Drop: the last second is far heavier than the last eight.
        if len(self.long) == self.long.maxlen and self.t - self.last_drop > 20:
            short_avg = sum(self.recent) / len(self.recent)
            long_avg = sum(self.long) / len(self.long)
            if short_avg > 2.5 * long_avg:
                self.last_drop = self.t
                events.add("drop")

        self.recent.append(bass)
        self.long.append(bass)
        return events

    def _update_bpm(self):
        if len(self.beat_times) < 4:
            return
        bpm = 60.0 / float(np.median(np.diff(self.beat_times)))
        while bpm < 60:
            bpm *= 2
        while bpm > 180:
            bpm /= 2
        self.bpm = bpm


class Booth:
    """Writes the scheduler state into the dj_state BPF map."""

    def __init__(self, dry_run, division):
        self.bpftool = None if dry_run else shutil.which("bpftool")
        if not dry_run and not self.bpftool:
            print("bpftool not found, running dry (printing only)", file=sys.stderr)
        if self.bpftool:
            # Old loads can leave stale dj_state maps around; the newest one is the live scheduler's.
            maps = json.loads(subprocess.run([self.bpftool, "-j", "map", "show"], check=True,
                                             capture_output=True, text=True).stdout)
            ids = [m["id"] for m in maps if m.get("name") == "dj_state"]
            if not ids:
                sys.exit("no dj_state map found: is scx_dj loaded? (make start)")
            self.map_id = str(max(ids))
        self.division = division
        self.beat_seq = 0
        self.drop_seq = 0

    def push(self, ears, events):
        if "beat" in events:
            self.beat_seq += 1
        if "drop" in events:
            self.drop_seq += 1
        slice_ns = max(1_000_000, int(60e9 / ears.bpm / self.division))
        value = struct.pack("<QIIIIII", slice_ns, self.beat_seq, self.drop_seq,
                            ears.bass, ears.treble, int(ears.silent), 0)

        if self.bpftool:
            subprocess.run(
                [self.bpftool, "map", "update", "id", self.map_id,
                 "key", "hex", "00", "00", "00", "00",
                 "value", "hex", *(f"{b:02x}" for b in value)],
                check=True)

        bar = lambda v: "#" * (v // 32) + "." * (8 - v // 32)
        if "drop" in events:
            print(f"{ears.t:7.1f}s  *** THE DROP *** everyone gets released")
        elif ears.silent:
            print(f"{ears.t:7.1f}s  ... silence: plain FIFO")
        elif "beat" not in events:
            print(f"{ears.t:7.1f}s  music! boosts back on")
        else:
            print(f"{ears.t:7.1f}s  beat {self.beat_seq:<5} {ears.bpm:5.1f} BPM  "
                  f"slice {slice_ns / 1e6:5.1f} ms  bass {bar(ears.bass)}  treble {bar(ears.treble)}")


def blocks_from_mic(sr):
    import sounddevice as sd
    q = queue.Queue()
    with sd.InputStream(samplerate=sr, channels=1, blocksize=BLOCK,
                        callback=lambda data, *_: q.put(data[:, 0].copy())):
        while True:
            yield q.get()


def blocks_from_file(path, play, fast=False):
    import soundfile as sf
    audio, sr = sf.read(path, dtype="float32", always_2d=True)
    mono = audio.mean(axis=1)
    if not play:
        start = time.monotonic()
        for i in range(0, len(mono) - BLOCK, BLOCK):
            if not fast:  # keep real-time pace so beats land when they would in the song
                time.sleep(max(0.0, start + i / sr - time.monotonic()))
            yield mono[i:i + BLOCK]
        return

    import sounddevice as sd
    q = queue.Queue()
    pos = 0

    def callback(out, frames, *_):
        nonlocal pos
        chunk = audio[pos:pos + frames]
        out[:len(chunk)] = chunk
        out[len(chunk):] = 0
        if len(chunk) < frames:
            q.put(None)
            raise sd.CallbackStop
        q.put(mono[pos:pos + frames].copy())
        pos += frames

    with sd.OutputStream(samplerate=sr, channels=audio.shape[1], blocksize=BLOCK,
                         callback=callback):
        while (block := q.get()) is not None:
            yield block


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--file", help="WAV/FLAC/OGG file to play (default: listen to the mic)")
    ap.add_argument("--no-play", action="store_true", help="follow the file in real time without playing it")
    ap.add_argument("--fast", action="store_true", help="with --no-play: analyse as fast as possible")
    ap.add_argument("--dry-run", action="store_true", help="print only, don't touch the BPF map")
    ap.add_argument("--division", type=int, default=4,
                    help="slices per beat: 1 = a whole beat per slice (painful), 4 = sixteenth notes")
    ap.add_argument("--rate", type=int, default=44100, help="mic sample rate")
    args = ap.parse_args()

    if args.file:
        import soundfile as sf
        sr = sf.info(args.file).samplerate
        source = blocks_from_file(args.file, play=not args.no_play, fast=args.fast)
    else:
        sr = args.rate
        source = blocks_from_mic(sr)

    ears = Ears(sr)
    booth = Booth(args.dry_run, args.division)
    try:
        for block in source:
            events = ears.feed(block)
            if events:
                booth.push(ears, events)
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
